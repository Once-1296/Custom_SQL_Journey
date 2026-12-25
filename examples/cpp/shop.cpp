// The shop example in C++ (examples/README.md): shop URI, with MAPSQL_PASSWORD for a server.
#include "mapsql.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

using mapsql::cpp::Database;
using mapsql::cpp::Statement;
using mapsql::cpp::Typed;

int main(int argc, char **argv)
{
    if (argc != 2)
    {
        std::cerr << "usage: shop URI\n";
        return 2;
    }
    try
    {
        const char *password = std::getenv("MAPSQL_PASSWORD");
        Database db = Database::Open(argv[1], password != nullptr ? password : "");

        // 1. The tables.
        db.Exec("CREATE TABLE customers (id BIGINT PRIMARY KEY, name TEXT NOT NULL);"
                "CREATE TABLE orders (id BIGINT PRIMARY KEY,"
                " customer BIGINT NOT NULL REFERENCES customers (id),"
                " amount DECIMAL(10, 2) NOT NULL, placed DATE NOT NULL, paid BOOLEAN NOT NULL)");

        // 2. Customers, with positional parameters.
        std::int64_t inserted = 0;
        Statement customer = db.Prepare("INSERT INTO customers VALUES (?, ?)");
        int id = 0;
        for (const char *name : {"Ada", "Grace", "Linus"})
        {
            customer.BindAll(++id, name).Run();
            inserted += db.Changes();
        }
        std::cout << "inserted " << inserted << " customers\n";

        // 3. Orders, with named parameters; decimals and dates are typed text.
        struct Order
        {
            int id, customer;
            const char *amount, *placed;
            bool paid;
        };
        inserted = 0;
        Statement order =
            db.Prepare("INSERT INTO orders VALUES (:id, :customer, :amount, :placed, :paid)");
        for (const Order &o :
             {Order{1, 1, "19.99", "2026-12-01", true}, Order{2, 1, "5.01", "2026-12-03", false},
              Order{3, 2, "120.00", "2026-12-02", true}})
        {
            order.Bind(":id", o.id)
                .Bind(":customer", o.customer)
                .Bind(":amount", Typed{MAPSQL_TYPE_DECIMAL, o.amount})
                .Bind(":placed", Typed{MAPSQL_TYPE_DATE, o.placed})
                .Bind(":paid", o.paid)
                .Run();
            inserted += db.Changes();
        }
        std::cout << "inserted " << inserted << " orders\n";

        // 4. Totals.
        Statement totals = db.Prepare("SELECT c.name, count(o.id), sum(o.amount)"
                                      " FROM customers c LEFT JOIN orders o ON o.customer = c.id"
                                      " GROUP BY c.name ORDER BY c.name");
        while (totals.Step())
        {
            std::cout << *totals.Text(0) << ' ' << totals.Int64(1) << ' '
                      << totals.Text(2).value_or("NULL") << '\n';
        }

        // 5. Typed values back.
        Statement recent =
            db.Prepare("SELECT id, amount, placed, paid FROM orders WHERE placed >= ? ORDER BY id");
        recent.Bind(1, Typed{MAPSQL_TYPE_DATE, "2026-12-02"});
        while (recent.Step())
        {
            std::cout << "order " << recent.Int64(0) << ' ' << *recent.Text(1) << ' '
                      << *recent.Text(2) << ' ' << (recent.Int64(3) != 0 ? "true" : "false")
                      << '\n';
        }

        // 6. An update.
        db.Exec("UPDATE orders SET paid = TRUE WHERE NOT paid");
        std::cout << "marked " << db.Changes() << " orders paid\n";

        // 7. An error, expected this time.
        try
        {
            db.Exec("INSERT INTO orders VALUES (4, 99, 1.00, CAST('2026-12-04' AS DATE), FALSE)");
        }
        catch (const mapsql::cpp::Error &error)
        {
            std::cout << "error " << error.CodeName() << ": " << error.what() << '\n';
        }

        // 8. A big integer: std::int64_t holds it exactly.
        Statement big = db.Prepare("SELECT 9007199254740993");
        big.Step();
        std::cout << "big " << big.Int64(0) << '\n';
    }
    catch (const mapsql::cpp::Error &error)
    {
        std::cerr << error.CodeName() << ": " << error.what() << '\n';
        return 1;
    }
    return 0;
}
