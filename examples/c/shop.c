/* The shop example in C (examples/README.md): shop URI, with MAPSQL_PASSWORD for a server. */
#include "mapsql.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

static mapsql_db *db;

/* Ends the program on an unexpected error; returns the code otherwise. */
static int Check(int code)
{
    if (code != MAPSQL_OK && code != MAPSQL_ROW && code != MAPSQL_DONE)
    {
        fprintf(stderr, "%s: %s\n", mapsql_errstr(code), mapsql_errmsg(db));
        exit(1);
    }
    return code;
}

static const char *TextOr(mapsql_stmt *stmt, int column, const char *null)
{
    const char *text = mapsql_column_text(stmt, column);
    return text != NULL ? text : null;
}

int main(int argc, char **argv)
{
    mapsql_stmt *stmt = NULL;
    int64_t inserted = 0;
    int i;
    if (argc != 2)
    {
        fprintf(stderr, "usage: shop URI\n");
        return 2;
    }
    if (mapsql_open(argv[1], getenv("MAPSQL_PASSWORD"), &db) != MAPSQL_OK)
    {
        fprintf(stderr, "can't open %s: %s\n", argv[1], mapsql_errmsg(db));
        return 1;
    }

    /* 1. The tables. */
    Check(mapsql_exec(db, "CREATE TABLE customers (id BIGINT PRIMARY KEY, name TEXT NOT NULL);"
                          "CREATE TABLE orders (id BIGINT PRIMARY KEY,"
                          " customer BIGINT NOT NULL REFERENCES customers (id),"
                          " amount DECIMAL(10, 2) NOT NULL, placed DATE NOT NULL,"
                          " paid BOOLEAN NOT NULL)"));

    /* 2. Customers, with positional parameters. */
    {
        static const char *names[] = {"Ada", "Grace", "Linus"};
        Check(mapsql_prepare(db, "INSERT INTO customers VALUES (?, ?)", &stmt));
        for (i = 0; i < 3; ++i)
        {
            Check(mapsql_bind_int64(stmt, 1, i + 1));
            Check(mapsql_bind_text(stmt, 2, names[i], -1));
            Check(mapsql_step(stmt));
            inserted += mapsql_changes(db);
        }
        mapsql_finalize(stmt);
        printf("inserted %" PRId64 " customers\n", inserted);
    }

    /* 3. Orders, with named parameters; C has no decimal or date type, so those are typed text. */
    {
        static const struct
        {
            int64_t id, customer;
            const char *amount, *placed;
            int paid;
        } orders[] = {{1, 1, "19.99", "2026-12-01", 1},
                      {2, 1, "5.01", "2026-12-03", 0},
                      {3, 2, "120.00", "2026-12-02", 1}};
        inserted = 0;
        Check(mapsql_prepare(
            db, "INSERT INTO orders VALUES (:id, :customer, :amount, :placed, :paid)", &stmt));
        for (i = 0; i < 3; ++i)
        {
            Check(mapsql_bind_int64(stmt, mapsql_bind_parameter_index(stmt, ":id"), orders[i].id));
            Check(mapsql_bind_int64(stmt, mapsql_bind_parameter_index(stmt, ":customer"),
                                    orders[i].customer));
            Check(mapsql_bind_typed(stmt, mapsql_bind_parameter_index(stmt, ":amount"),
                                    MAPSQL_TYPE_DECIMAL, orders[i].amount, -1));
            Check(mapsql_bind_typed(stmt, mapsql_bind_parameter_index(stmt, ":placed"),
                                    MAPSQL_TYPE_DATE, orders[i].placed, -1));
            Check(
                mapsql_bind_bool(stmt, mapsql_bind_parameter_index(stmt, ":paid"), orders[i].paid));
            Check(mapsql_step(stmt));
            inserted += mapsql_changes(db);
        }
        mapsql_finalize(stmt);
        printf("inserted %" PRId64 " orders\n", inserted);
    }

    /* 4. Totals. */
    Check(mapsql_prepare(db,
                         "SELECT c.name, count(o.id), sum(o.amount)"
                         " FROM customers c LEFT JOIN orders o ON o.customer = c.id"
                         " GROUP BY c.name ORDER BY c.name",
                         &stmt));
    while (Check(mapsql_step(stmt)) == MAPSQL_ROW)
    {
        printf("%s %" PRId64 " %s\n", mapsql_column_text(stmt, 0), mapsql_column_int64(stmt, 1),
               TextOr(stmt, 2, "NULL"));
    }
    mapsql_finalize(stmt);

    /* 5. Typed values back. */
    Check(mapsql_prepare(
        db, "SELECT id, amount, placed, paid FROM orders WHERE placed >= ? ORDER BY id", &stmt));
    Check(mapsql_bind_typed(stmt, 1, MAPSQL_TYPE_DATE, "2026-12-02", -1));
    while (Check(mapsql_step(stmt)) == MAPSQL_ROW)
    {
        printf("order %" PRId64 " %s %s %s\n", mapsql_column_int64(stmt, 0),
               mapsql_column_text(stmt, 1), mapsql_column_text(stmt, 2),
               mapsql_column_int64(stmt, 3) ? "true" : "false");
    }
    mapsql_finalize(stmt);

    /* 6. An update. */
    Check(mapsql_exec(db, "UPDATE orders SET paid = TRUE WHERE NOT paid"));
    printf("marked %" PRId64 " orders paid\n", mapsql_changes(db));

    /* 7. An error, expected this time. */
    {
        const int code = mapsql_exec(db, "INSERT INTO orders VALUES (4, 99, 1.00, "
                                         "CAST('2026-12-04' AS DATE), FALSE)");
        printf("error %s: %s\n", mapsql_errstr(code), mapsql_errmsg(db));
    }

    /* 8. A big integer: C's int64_t holds it exactly. */
    Check(mapsql_prepare(db, "SELECT 9007199254740993", &stmt));
    Check(mapsql_step(stmt));
    printf("big %" PRId64 "\n", mapsql_column_int64(stmt, 0));
    mapsql_finalize(stmt);

    mapsql_close(db);
    return 0;
}
