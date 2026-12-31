/*
 * The C API's test suite, in C, run once against an embedded database and once against a
 * mapsqld server in this process: the same calls must behave the same in both modes.
 *
 *     mapsql_capi_test embedded DIR    a database file in DIR
 *     mapsql_capi_test server DIR      a server on a free port, serving a file in DIR
 *
 * Each check prints what failed; the exit code is the number of failures (capped at 100).
 */
#include "mapsql.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
static const char *test_name = "";

#define CHECK(condition)                                                                           \
    do                                                                                             \
    {                                                                                              \
        if (!(condition))                                                                          \
        {                                                                                          \
            printf("FAILED %s, line %d: %s\n", test_name, __LINE__, #condition);                   \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)

#define CHECK_CODE(call, expected)                                                                 \
    do                                                                                             \
    {                                                                                              \
        const int code_ = (call);                                                                  \
        if (code_ != (expected))                                                                   \
        {                                                                                          \
            printf("FAILED %s, line %d: %s gave %s, not %s (%s)\n", test_name, __LINE__, #call,    \
                   mapsql_errstr(code_), mapsql_errstr(expected), mapsql_errmsg(db));              \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)

#define CHECK_TEXT(actual, expected)                                                               \
    do                                                                                             \
    {                                                                                              \
        const char *actual_ = (actual);                                                            \
        if (actual_ == NULL || strcmp(actual_, (expected)) != 0)                                   \
        {                                                                                          \
            printf("FAILED %s, line %d: %s is \"%s\", not \"%s\"\n", test_name, __LINE__, #actual, \
                   actual_ != NULL ? actual_ : "(null)", (expected));                              \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)

static void Begin(const char *name)
{
    test_name = name;
}

/* Runs a one-value query and returns the value as text (copied into a static buffer). */
static const char *One(mapsql_db *db, const char *sql)
{
    static char text[256];
    mapsql_stmt *stmt = NULL;
    strcpy(text, "(error)");
    if (mapsql_prepare(db, sql, &stmt) == MAPSQL_OK && mapsql_step(stmt) == MAPSQL_ROW)
    {
        const char *value = mapsql_column_text(stmt, 0);
        snprintf(text, sizeof(text), "%s", value != NULL ? value : "(null)");
    }
    mapsql_finalize(stmt);
    return text;
}

static void TestVersionAndCodes(mapsql_db *db)
{
    Begin("version and codes");
    CHECK(strlen(mapsql_version()) > 0);
    CHECK_TEXT(mapsql_errstr(MAPSQL_DATA_ERROR), "DataError");
    CHECK_TEXT(mapsql_errstr(MAPSQL_ROW), "Row");
    CHECK_TEXT(mapsql_errstr(MAPSQL_DONE), "Done");
    CHECK_TEXT(One(db, "SELECT 1 + 1"), "2");
}

static void TestExecAndErrors(mapsql_db *db)
{
    Begin("exec and errors");
    CHECK_CODE(mapsql_exec(db, "CREATE TABLE people (id BIGINT PRIMARY KEY, name TEXT, "
                               "score DECIMAL(5, 2), born DATE, photo BLOB, ok BOOLEAN);"
                               "INSERT INTO people VALUES (1, 'ada', 9.5, CAST('1815-12-10' AS "
                               "DATE), X'CAFE', TRUE), (2, NULL, NULL, NULL, NULL, NULL)"),
               MAPSQL_OK);
    CHECK_CODE(mapsql_exec(db, "SELECT FROM"), MAPSQL_SYNTAX_ERROR);
    CHECK(mapsql_error_offset(db) >= 0);
    CHECK_CODE(mapsql_exec(db, "SELECT nope FROM people"), MAPSQL_NOT_FOUND);
    CHECK_TEXT(mapsql_errmsg(db), "there is no column nope");
    CHECK(mapsql_error_offset(db) == 7); /* where `nope` starts */
    CHECK_CODE(mapsql_exec(db, "INSERT INTO people (id) VALUES (1)"), MAPSQL_CONSTRAINT_VIOLATION);
    CHECK_CODE(mapsql_exec(db, "SELECT 1 / 0"), MAPSQL_DATA_ERROR);
    CHECK_CODE(mapsql_exec(db, "RAISE 'stop'"), MAPSQL_RAISED);
    CHECK_TEXT(mapsql_errmsg(db), "stop");
    CHECK_CODE(mapsql_exec(db, "SELECT 1"), MAPSQL_OK);
    CHECK(mapsql_errcode(db) == MAPSQL_OK);
    CHECK(mapsql_error_offset(db) == -1);
}

static void TestColumns(mapsql_db *db)
{
    mapsql_stmt *stmt = NULL;
    Begin("columns");
    CHECK_CODE(mapsql_prepare(db,
                              "SELECT id, name, score, born, photo, ok, score * 2.0 AS twice "
                              "FROM people ORDER BY id",
                              &stmt),
               MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_ROW);
    CHECK(mapsql_column_count(stmt) == 7);
    CHECK_TEXT(mapsql_column_name(stmt, 1), "name");
    CHECK_TEXT(mapsql_column_name(stmt, 6), "twice");
    CHECK(mapsql_column_type(stmt, 0) == MAPSQL_TYPE_BIGINT);
    CHECK(mapsql_column_type(stmt, 2) == MAPSQL_TYPE_DECIMAL);
    CHECK_TEXT(mapsql_column_decltype(stmt, 2), "DECIMAL(5, 2)");
    CHECK(mapsql_column_int64(stmt, 0) == 1);
    CHECK_TEXT(mapsql_column_text(stmt, 1), "ada");
    CHECK_TEXT(mapsql_column_text(stmt, 2), "9.50");
    CHECK(mapsql_column_int64(stmt, 2) == 10); /* rounded half away from zero */
    CHECK(fabs(mapsql_column_double(stmt, 2) - 9.5) < 1e-12);
    CHECK_TEXT(mapsql_column_text(stmt, 3), "1815-12-10");
    CHECK(mapsql_column_bytes(stmt, 4) == 2);
    CHECK(memcmp(mapsql_column_blob(stmt, 4), "\xCA\xFE", 2) == 0);
    CHECK(mapsql_column_int64(stmt, 5) == 1);
    CHECK_TEXT(mapsql_column_text(stmt, 5), "TRUE");
    CHECK_TEXT(mapsql_column_text(stmt, 6), "19.000");
    CHECK(mapsql_column_is_null(stmt, 1) == 0);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_ROW);
    CHECK(mapsql_column_is_null(stmt, 1) == 1);
    CHECK(mapsql_column_text(stmt, 1) == NULL);
    CHECK(mapsql_column_int64(stmt, 2) == 0);
    CHECK(mapsql_column_blob(stmt, 4) == NULL);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_DONE);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_DONE);
    /* Out of range: nothing, not a crash. */
    CHECK(mapsql_column_text(stmt, 99) == NULL);
    CHECK(mapsql_column_name(stmt, -1) == NULL);
    mapsql_finalize(stmt);
    /* A sum of DECIMALs has 38 digits: text has them all, a double and an integer the nearest. */
    CHECK_CODE(mapsql_prepare(db,
                              "SELECT sum(x), sum(x) * 0 FROM (SELECT 9999999999999999.99 AS x "
                              "UNION ALL SELECT 9999999999999999.99) t",
                              &stmt),
               MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_ROW);
    CHECK(mapsql_column_type(stmt, 0) == MAPSQL_TYPE_DECIMAL);
    CHECK_TEXT(mapsql_column_decltype(stmt, 0), "DECIMAL(38, 2)");
    CHECK_TEXT(mapsql_column_text(stmt, 0), "19999999999999999.98");
    CHECK(fabs(mapsql_column_double(stmt, 0) - 2e16) < 4.0);
    CHECK(mapsql_column_int64(stmt, 0) == 20000000000000000LL);
    CHECK_TEXT(mapsql_column_text(stmt, 1), "0.00");
    mapsql_finalize(stmt);
}

static void TestParameters(mapsql_db *db)
{
    mapsql_stmt *stmt = NULL;
    Begin("parameters");
    CHECK_CODE(
        mapsql_prepare(db, "INSERT INTO people (id, name, score) VALUES (?, :name, ?)", &stmt),
        MAPSQL_OK);
    CHECK(mapsql_bind_parameter_count(stmt) == 3);
    CHECK(mapsql_bind_parameter_index(stmt, ":name") == 2);
    CHECK(mapsql_bind_parameter_index(stmt, ":nope") == 0);
    CHECK_TEXT(mapsql_bind_parameter_name(stmt, 2), ":name");
    CHECK(mapsql_bind_parameter_name(stmt, 1) == NULL);
    CHECK(mapsql_bind_parameter_name(stmt, 4) == NULL);
    CHECK_CODE(mapsql_bind_int64(stmt, 1, 3), MAPSQL_OK);
    CHECK_CODE(mapsql_bind_text(stmt, 2, "bob", -1), MAPSQL_OK);
    CHECK_CODE(mapsql_bind_double(stmt, 3, 4.25), MAPSQL_OK);
    CHECK(mapsql_stmt_changes(stmt) == -1); /* it hasn't run */
    CHECK_CODE(mapsql_step(stmt), MAPSQL_DONE);
    CHECK(mapsql_changes(db) == 1);
    CHECK(mapsql_stmt_changes(stmt) == 1);
    /* Rebinding runs the statement again with the new values; unbound parameters are NULL. */
    CHECK_CODE(mapsql_bind_int64(stmt, 1, 4), MAPSQL_OK);
    CHECK_CODE(mapsql_clear_bindings(stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_bind_int64(stmt, 1, 4), MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_DONE);
    CHECK_CODE(mapsql_bind_int64(stmt, 4, 1), MAPSQL_INVALID_ARGUMENT);
    CHECK_TEXT(mapsql_errmsg(db), "parameter 4 is out of range: the statement has 3");
    mapsql_finalize(stmt);
    CHECK_TEXT(One(db, "SELECT name || ' ' || CAST(score AS TEXT) FROM people WHERE id = 3"),
               "bob 4.25");
    CHECK_TEXT(One(db, "SELECT name IS NULL FROM people WHERE id = 4"), "TRUE");

    /* A statement runs again after mapsql_reset, with the same bindings. */
    CHECK_CODE(mapsql_prepare(db, "SELECT count(*) FROM people WHERE id >= ?", &stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_bind_int64(stmt, 1, 2), MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_ROW);
    CHECK(mapsql_column_int64(stmt, 0) == 3);
    CHECK_CODE(mapsql_exec(db, "DELETE FROM people WHERE id = 4"), MAPSQL_OK);
    CHECK_CODE(mapsql_reset(stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_ROW);
    CHECK(mapsql_column_int64(stmt, 0) == 2);
    mapsql_finalize(stmt);

    /* Text and blobs with zero bytes inside, by length. */
    CHECK_CODE(mapsql_prepare(db, "SELECT octet_length(?), length(?)", &stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_bind_blob(stmt, 1, "a\0b", 3), MAPSQL_OK);
    CHECK_CODE(mapsql_bind_text(stmt, 2, "h\xC3\xA9llo", 6), MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_ROW);
    CHECK(mapsql_column_int64(stmt, 0) == 3);
    CHECK(mapsql_column_int64(stmt, 1) == 5);
    mapsql_finalize(stmt);

    /* Types are checked when the statement runs, against the values given. */
    CHECK_CODE(mapsql_prepare(db, "SELECT ? + 1", &stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_bind_text(stmt, 1, "x", -1), MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_TYPE_ERROR);
    mapsql_finalize(stmt);
}

static void TestStatementChanges(mapsql_db *db)
{
    mapsql_stmt *stmt = NULL;
    Begin("statement changes");
    /* A statement that changes nothing is -1, though the connection remembers the last count. */
    CHECK_CODE(mapsql_exec(db, "UPDATE people SET score = 2"), MAPSQL_OK);
    CHECK_CODE(mapsql_prepare(db, "CREATE TABLE nothing (a BIGINT)", &stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_DONE);
    CHECK(mapsql_stmt_changes(stmt) == -1);
    CHECK(mapsql_changes(db) == 3);
    mapsql_finalize(stmt);
    CHECK_CODE(mapsql_prepare(db, "DELETE FROM nothing", &stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_DONE);
    CHECK(mapsql_stmt_changes(stmt) == 0);
    mapsql_finalize(stmt);
    CHECK(mapsql_stmt_changes(NULL) == -1);
}

static void TestTransactions(mapsql_db *db)
{
    mapsql_stmt *stmt = NULL;
    Begin("transactions");
    CHECK(mapsql_in_transaction(db) == 0);
    CHECK_CODE(mapsql_exec(db, "BEGIN"), MAPSQL_OK);
    CHECK(mapsql_in_transaction(db) == 1);
    CHECK_CODE(mapsql_exec(db, "DELETE FROM people"), MAPSQL_OK);
    /* A failed statement leaves the transaction going. */
    CHECK_CODE(mapsql_exec(db, "SELECT * FROM nowhere"), MAPSQL_NOT_FOUND);
    CHECK(mapsql_in_transaction(db) == 1);
    CHECK_CODE(mapsql_exec(db, "ROLLBACK"), MAPSQL_OK);
    CHECK(mapsql_in_transaction(db) == 0);
    /* Nothing was deleted, and a prepared statement's BEGIN counts too. */
    CHECK_CODE(mapsql_prepare(db, "SELECT count(*) FROM people", &stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_ROW);
    CHECK(mapsql_column_int64(stmt, 0) == 3);
    mapsql_finalize(stmt);
    CHECK_CODE(mapsql_prepare(db, "BEGIN", &stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_DONE);
    mapsql_finalize(stmt);
    CHECK(mapsql_in_transaction(db) == 1);
    CHECK_CODE(mapsql_exec(db, "COMMIT"), MAPSQL_OK);
    CHECK(mapsql_in_transaction(db) == 0);
    CHECK(mapsql_in_transaction(NULL) == 0);
}

static void TestBatches(mapsql_db *db)
{
    mapsql_stmt *stmt = NULL;
    int64_t i;
    Begin("batches");
    CHECK_CODE(mapsql_exec(db, "CREATE TABLE readings (id BIGINT PRIMARY KEY, value DOUBLE)"),
               MAPSQL_OK);
    CHECK_CODE(mapsql_prepare(db, "INSERT INTO readings VALUES (?, ?)", &stmt), MAPSQL_OK);
    for (i = 1; i <= 1000; ++i)
    {
        mapsql_bind_int64(stmt, 1, i);
        mapsql_bind_double(stmt, 2, (double)i / 4);
        CHECK_CODE(mapsql_add_batch(stmt), MAPSQL_OK);
    }
    CHECK_CODE(mapsql_run_batch(stmt), MAPSQL_DONE);
    CHECK(mapsql_stmt_changes(stmt) == 1000);
    CHECK(mapsql_changes(db) == 1000);
    /* A batch with a key that is there already changes nothing, and empties itself. */
    mapsql_bind_int64(stmt, 1, 1001);
    CHECK_CODE(mapsql_add_batch(stmt), MAPSQL_OK);
    mapsql_bind_int64(stmt, 1, 7);
    CHECK_CODE(mapsql_add_batch(stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_run_batch(stmt), MAPSQL_CONSTRAINT_VIOLATION);
    CHECK_CODE(mapsql_run_batch(stmt), MAPSQL_DONE);
    CHECK(mapsql_stmt_changes(stmt) == 0);
    /* A reset drops a batch not yet run (a binding saw its next row fail, say). */
    mapsql_bind_int64(stmt, 1, 1002);
    CHECK_CODE(mapsql_add_batch(stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_reset(stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_run_batch(stmt), MAPSQL_DONE);
    CHECK(mapsql_stmt_changes(stmt) == 0);
    mapsql_finalize(stmt);
    CHECK_CODE(mapsql_prepare(db, "SELECT count(*), sum(value) FROM readings", &stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_ROW);
    CHECK(mapsql_column_int64(stmt, 0) == 1000);
    CHECK(mapsql_column_double(stmt, 1) == 125125.0);
    mapsql_finalize(stmt);
    /* The rows a batch returns come from mapsql_step. */
    CHECK_CODE(mapsql_prepare(db, "DELETE FROM readings WHERE id = ? RETURNING value", &stmt),
               MAPSQL_OK);
    mapsql_bind_int64(stmt, 1, 4);
    CHECK_CODE(mapsql_add_batch(stmt), MAPSQL_OK);
    mapsql_bind_int64(stmt, 1, 8);
    CHECK_CODE(mapsql_add_batch(stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_run_batch(stmt), MAPSQL_DONE);
    CHECK(mapsql_stmt_changes(stmt) == 2);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_ROW);
    CHECK(mapsql_column_double(stmt, 0) == 1.0);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_ROW);
    CHECK(mapsql_column_double(stmt, 0) == 2.0);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_DONE);
    mapsql_finalize(stmt);
    CHECK_CODE(mapsql_exec(db, "DROP TABLE readings"), MAPSQL_OK);
    CHECK_CODE(mapsql_add_batch(NULL), MAPSQL_INVALID_ARGUMENT);
    CHECK_CODE(mapsql_run_batch(NULL), MAPSQL_INVALID_ARGUMENT);
}

static void TestTypedBindings(mapsql_db *db)
{
    mapsql_stmt *stmt = NULL;
    Begin("typed bindings");
    /* Exact decimals and dates go in as text, read as their type. */
    CHECK_CODE(mapsql_prepare(db, "SELECT ?, ?, ?, ?, ?, ?", &stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_bind_typed(stmt, 1, MAPSQL_TYPE_DECIMAL, "12.30", -1), MAPSQL_OK);
    CHECK_CODE(mapsql_bind_typed(stmt, 2, MAPSQL_TYPE_DECIMAL, " -0.05 ", -1), MAPSQL_OK);
    CHECK_CODE(mapsql_bind_typed(stmt, 3, MAPSQL_TYPE_DECIMAL, "42", -1), MAPSQL_OK);
    CHECK_CODE(mapsql_bind_typed(stmt, 4, MAPSQL_TYPE_DATE, "2026-12-24", -1), MAPSQL_OK);
    CHECK_CODE(mapsql_bind_typed(stmt, 5, MAPSQL_TYPE_TIMESTAMP, "2026-12-24 18:30:00.5", -1),
               MAPSQL_OK);
    CHECK_CODE(mapsql_bind_typed(stmt, 6, MAPSQL_TYPE_TIME, "07:05:00", -1), MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_ROW);
    CHECK_TEXT(mapsql_column_text(stmt, 0), "12.30");
    /* The scale written, and the most digits: every 2-place decimal has one type. */
    CHECK_TEXT(mapsql_column_decltype(stmt, 0), "DECIMAL(18, 2)");
    CHECK_TEXT(mapsql_column_text(stmt, 1), "-0.05");
    CHECK_TEXT(mapsql_column_decltype(stmt, 1), "DECIMAL(18, 2)");
    CHECK_TEXT(mapsql_column_decltype(stmt, 2), "DECIMAL(18, 0)");
    CHECK(mapsql_column_type(stmt, 3) == MAPSQL_TYPE_DATE);
    CHECK_TEXT(mapsql_column_text(stmt, 3), "2026-12-24");
    CHECK_TEXT(mapsql_column_text(stmt, 4), "2026-12-24 18:30:00.5");
    CHECK_TEXT(mapsql_column_text(stmt, 5), "07:05:00");
    mapsql_finalize(stmt);

    /* They go into columns of their type, which text can't. */
    CHECK_CODE(mapsql_exec(db, "CREATE TABLE days (d DATE, amount DECIMAL(8, 2))"), MAPSQL_OK);
    CHECK_CODE(mapsql_prepare(db, "INSERT INTO days VALUES (?, ?)", &stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_bind_text(stmt, 1, "2026-01-02", -1), MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_TYPE_ERROR);
    CHECK_CODE(mapsql_bind_typed(stmt, 1, MAPSQL_TYPE_DATE, "2026-01-02", -1), MAPSQL_OK);
    CHECK_CODE(mapsql_bind_typed(stmt, 2, MAPSQL_TYPE_DECIMAL, "0.1", -1), MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_DONE);
    mapsql_finalize(stmt);
    CHECK_TEXT(One(db, "SELECT CAST(d AS TEXT) || ' ' || CAST(amount * 3 AS TEXT) FROM days"),
               "2026-01-02 0.30");

    /* Text that isn't its type, and types it can't be. */
    CHECK_CODE(mapsql_prepare(db, "SELECT ?", &stmt), MAPSQL_OK);
    CHECK_CODE(mapsql_bind_typed(stmt, 1, MAPSQL_TYPE_DECIMAL, "1e5", -1), MAPSQL_DATA_ERROR);
    CHECK_TEXT(mapsql_errmsg(db),
               "can't read `'1e5'` as a DECIMAL: it needs digits with an optional point, at most "
               "18");
    CHECK_CODE(mapsql_bind_typed(stmt, 1, MAPSQL_TYPE_DATE, "2026-02-30", -1), MAPSQL_DATA_ERROR);
    CHECK_CODE(mapsql_bind_typed(stmt, 1, MAPSQL_TYPE_VARCHAR, "x", -1), MAPSQL_INVALID_ARGUMENT);
    CHECK_CODE(mapsql_bind_typed(stmt, 9, MAPSQL_TYPE_TEXT, "x", -1), MAPSQL_INVALID_ARGUMENT);
    CHECK_CODE(mapsql_bind_typed(stmt, 1, MAPSQL_TYPE_TEXT, NULL, 0), MAPSQL_OK);
    CHECK_CODE(mapsql_step(stmt), MAPSQL_ROW);
    CHECK(mapsql_column_is_null(stmt, 0));
    mapsql_finalize(stmt);
}

static void TestPrepareMistakes(mapsql_db *db)
{
    mapsql_stmt *stmt = NULL;
    Begin("prepare mistakes");
    CHECK_CODE(mapsql_prepare(db, "SELECT 1; SELECT 2", &stmt), MAPSQL_INVALID_ARGUMENT);
    CHECK(stmt == NULL);
    CHECK_CODE(mapsql_prepare(db, "   ", &stmt), MAPSQL_INVALID_ARGUMENT);
    CHECK_CODE(mapsql_prepare(db, "SELECT (", &stmt), MAPSQL_SYNTAX_ERROR);
    CHECK_CODE(mapsql_prepare(db, "SELECT ?0", &stmt), MAPSQL_SYNTAX_ERROR);
    CHECK_CODE(mapsql_prepare(db, "SELECT 1;", &stmt), MAPSQL_OK);
    mapsql_finalize(stmt);
    CHECK(mapsql_finalize(NULL) == MAPSQL_OK);
}

static void TestScriptsKeepTheirVariables(mapsql_db *db)
{
    Begin("scripts");
    CHECK_CODE(mapsql_exec(db, "LET total = 0;"
                               "FOR p IN (SELECT id FROM people) DO SET total = total + p.id; "
                               "END FOR;"),
               MAPSQL_OK);
    /* The connection's session keeps top-level variables between calls. */
    CHECK_TEXT(One(db, "SELECT total"), "6");
    CHECK_CODE(mapsql_exec(db, "CREATE FUNCTION twice(x BIGINT) RETURNS BIGINT AS BEGIN "
                               "RETURN x * 2; END"),
               MAPSQL_OK);
    CHECK_TEXT(One(db, "SELECT twice(21)"), "42");
    CHECK_CODE(mapsql_exec(db, "UPDATE people SET score = 1"), MAPSQL_OK);
    CHECK(mapsql_changes(db) == 3);
}

static void TestStoppingStatements(mapsql_db *db, int server)
{
    mapsql_db *limited = NULL;
    Begin("stopping statements");
    CHECK_TEXT(mapsql_errstr(MAPSQL_INTERRUPTED), "Interrupted");
    CHECK_CODE(mapsql_interrupt(NULL), MAPSQL_INVALID_ARGUMENT);
    CHECK_CODE(mapsql_statement_timeout(NULL, 10), MAPSQL_INVALID_ARGUMENT);
    if (server)
    {
        /* A server stops long statements itself (mapsqld --statement-timeout). */
        CHECK_CODE(mapsql_interrupt(db), MAPSQL_NOT_SUPPORTED);
        CHECK_CODE(mapsql_statement_timeout(db, 10), MAPSQL_NOT_SUPPORTED);
        CHECK_TEXT(mapsql_errmsg(db), "a server sets the time limit of its statements itself "
                                      "(mapsqld --statement-timeout)");
        return;
    }
    /* With nothing running, an interrupt does nothing: the next statement runs to its end. */
    CHECK_CODE(mapsql_interrupt(db), MAPSQL_OK);
    CHECK_TEXT(One(db, "SELECT 40 + 2"), "42");
    CHECK_CODE(mapsql_statement_timeout(db, -1), MAPSQL_INVALID_ARGUMENT);
    CHECK_TEXT(mapsql_errmsg(db),
               "a statement's time limit is 0 (none) or more milliseconds, not -1");
    /* A time limit from the URI, then none. */
    CHECK_CODE(mapsql_open(":memory:?statement_timeout=20", NULL, &limited), MAPSQL_OK);
    CHECK_CODE(mapsql_exec(limited, "WHILE TRUE DO END WHILE"), MAPSQL_INTERRUPTED);
    CHECK_TEXT(mapsql_errmsg(limited), "the statement ran longer than its time limit of 20 ms; "
                                       "make it do less, or raise the limit (statement_timeout)");
    CHECK_CODE(mapsql_statement_timeout(limited, 0), MAPSQL_OK);
    CHECK_TEXT(One(limited, "SELECT 1"), "1");
    mapsql_close(limited);
}

static void TestOpenMistakes(void)
{
    mapsql_db *db = NULL;
    Begin("open mistakes");
    CHECK_CODE(mapsql_open("mapsql://nobody", NULL, &db), MAPSQL_INVALID_ARGUMENT);
    CHECK_TEXT(mapsql_errmsg(db),
               "the URI mapsql://nobody needs a user: mapsql://USER@HOST[:PORT]");
    mapsql_close(db);
    CHECK_CODE(mapsql_open("mapsql://ada@localhost?server_key=abc", NULL, &db),
               MAPSQL_INVALID_ARGUMENT);
    CHECK_TEXT(mapsql_errmsg(db), "the URI mapsql://ada@localhost?server_key=abc has a server_key "
                                  "that isn't 64 hexadecimal digits");
    mapsql_close(db);
    CHECK_CODE(mapsql_open("mapsql://ada@localhost?key=abc", NULL, &db), MAPSQL_INVALID_ARGUMENT);
    CHECK_TEXT(mapsql_errmsg(db),
               "the URI mapsql://ada@localhost?key=abc has an unknown option key");
    mapsql_close(db);
    CHECK_CODE(mapsql_open("file:", NULL, &db), MAPSQL_INVALID_ARGUMENT);
    mapsql_close(db);
    CHECK_CODE(mapsql_open(":memory:?cache_pages=0", NULL, &db), MAPSQL_INVALID_ARGUMENT);
    CHECK_TEXT(mapsql_errmsg(db),
               "the URI :memory:?cache_pages=0 has cache_pages that isn't a positive number");
    mapsql_close(db);
    CHECK_CODE(mapsql_open(":memory:?cache_pages=64&password_iterations=1000", NULL, &db),
               MAPSQL_OK);
    CHECK_CODE(mapsql_exec(db, "SELECT 1"), MAPSQL_OK);
    mapsql_close(db);
    CHECK_CODE(mapsql_open("file:/nonexistent-dir/x.db", NULL, &db), MAPSQL_NOT_FOUND);
    mapsql_close(db);
    CHECK(mapsql_close(NULL) == MAPSQL_OK);
#ifdef MAPSQL_OMIT_NETWORK
    /* Built without the network, a mapsql:// URI is still checked, then refused. */
    CHECK_CODE(mapsql_open("mapsql://ada@localhost", NULL, &db), MAPSQL_NOT_SUPPORTED);
    CHECK_TEXT(mapsql_errmsg(db), "this MapSQL was built without the network "
                                  "(MAPSQL_OMIT_NETWORK), so it opens files and :memory:, not "
                                  "mapsql://ada@localhost");
    mapsql_close(db);
    {
        mapsql_server *server = NULL;
        CHECK_CODE(mapsql_server_start(":memory:", "127.0.0.1", 0, &server), MAPSQL_NOT_SUPPORTED);
        CHECK_TEXT(mapsql_server_errmsg(server),
                   "this MapSQL was built without the network (MAPSQL_OMIT_NETWORK)");
        CHECK(mapsql_server_port(server) == 0);
        CHECK(mapsql_server_stop(server) == MAPSQL_OK);
    }
#endif
}

/* Opens the connection under test; see main. */
static mapsql_db *OpenForMode(const char *mode, const char *dir, mapsql_server **server)
{
    char path[1024];
    char uri[1200];
    mapsql_db *db = NULL;
    snprintf(path, sizeof(path), "%s/capi_%s.db", dir, mode);
    remove(path);
    snprintf(uri, sizeof(uri), "file:%s?password_iterations=1000", path);
    if (strcmp(mode, "embedded") == 0)
    {
        if (mapsql_open(uri, NULL, &db) != MAPSQL_OK)
        {
            printf("can't open %s: %s\n", uri, mapsql_errmsg(db));
            exit(100);
        }
        return db;
    }
    /* Server mode: a user made in the file first (who may create tables, and so owns the ones
       the tests make), then a server for it and a login. */
    if (mapsql_open(uri, NULL, &db) != MAPSQL_OK ||
        mapsql_exec(db, "CREATE USER ada WITH PASSWORD 'hunter2'") != MAPSQL_OK ||
        mapsql_exec(db, "GRANT CREATE ON DATABASE TO ada") != MAPSQL_OK)
    {
        printf("can't prepare %s: %s\n", uri, mapsql_errmsg(db));
        exit(100);
    }
    mapsql_close(db);
    if (mapsql_server_start(path, "127.0.0.1", 0, server) != MAPSQL_OK)
    {
        printf("can't start a server: %s\n", mapsql_server_errmsg(*server));
        exit(100);
    }
    snprintf(uri, sizeof(uri), "mapsql://ada@127.0.0.1:%d", mapsql_server_port(*server));
    db = NULL;
    if (mapsql_open(uri, "wrong", &db) != MAPSQL_PERMISSION_DENIED)
    {
        printf("FAILED login: a wrong password got in (%s)\n", mapsql_errmsg(db));
        ++failures;
    }
    mapsql_close(db);
    db = NULL;
    if (mapsql_open(uri, "hunter2", &db) != MAPSQL_OK)
    {
        printf("can't log in to %s: %s\n", uri, mapsql_errmsg(db));
        exit(100);
    }
    return db;
}

int main(int argc, char **argv)
{
    mapsql_server *server = NULL;
    mapsql_db *db;
    if (argc != 3 || (strcmp(argv[1], "embedded") != 0 && strcmp(argv[1], "server") != 0))
    {
        printf("usage: mapsql_capi_test embedded|server DIR\n");
        return 100;
    }
    db = OpenForMode(argv[1], argv[2], &server);
    TestVersionAndCodes(db);
    TestExecAndErrors(db);
    TestColumns(db);
    TestParameters(db);
    TestTypedBindings(db);
    TestPrepareMistakes(db);
    TestStatementChanges(db);
    TestTransactions(db);
    TestBatches(db);
    TestScriptsKeepTheirVariables(db);
    TestStoppingStatements(db, strcmp(argv[1], "server") == 0);
    TestOpenMistakes();
    mapsql_close(db);
    mapsql_server_stop(server);
    printf("%s: %d failure(s)\n", argv[1], failures);
    return failures > 100 ? 100 : failures;
}
