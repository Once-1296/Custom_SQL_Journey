//! The shop example in Rust (examples/README.md): shop URI, with MAPSQL_PASSWORD for a server.

use mapsql::{params, Connection, Value};

fn main() -> Result<(), mapsql::Error> {
    let uri = std::env::args().nth(1).expect("usage: shop URI");
    let password = std::env::var("MAPSQL_PASSWORD").ok();
    let db = Connection::open_with_password(&uri, password.as_deref())?;

    // 1. The tables.
    db.exec(
        "CREATE TABLE customers (id BIGINT PRIMARY KEY, name TEXT NOT NULL);\
         CREATE TABLE orders (id BIGINT PRIMARY KEY,\
         customer BIGINT NOT NULL REFERENCES customers (id),\
         amount DECIMAL(10, 2) NOT NULL, placed DATE NOT NULL, paid BOOLEAN NOT NULL)",
    )?;

    // 2. Customers, with positional parameters.
    let mut insert_customer = db.prepare("INSERT INTO customers VALUES (?, ?)")?;
    let mut inserted = 0;
    for (id, name) in [(1, "Ada"), (2, "Grace"), (3, "Linus")] {
        inserted += insert_customer.execute(params![id, name])?;
    }
    println!("inserted {inserted} customers");

    // 3. Orders, with named parameters; Value::Decimal and Value::Date carry exact text.
    let mut insert_order =
        db.prepare("INSERT INTO orders VALUES (:id, :customer, :amount, :placed, :paid)")?;
    inserted = 0;
    for (id, customer, amount, placed, paid) in [
        (1, 1, "19.99", "2026-12-01", true),
        (2, 1, "5.01", "2026-12-03", false),
        (3, 2, "120.00", "2026-12-02", true),
    ] {
        insert_order
            .bind_name(":id", id)?
            .bind_name(":customer", customer)?
            .bind_name(":amount", Value::Decimal(amount.into()))?
            .bind_name(":placed", Value::Date(placed.into()))?
            .bind_name(":paid", paid)?;
        inserted += insert_order.execute(params![])?;
    }
    println!("inserted {inserted} orders");

    // 4. Totals.
    let mut totals = db.prepare(
        "SELECT c.name, count(o.id), sum(o.amount) \
         FROM customers c LEFT JOIN orders o ON o.customer = c.id \
         GROUP BY c.name ORDER BY c.name",
    )?;
    for row in totals.query(params![])? {
        let row = row?;
        let total: Option<String> = row.get(2)?;
        println!(
            "{} {} {}",
            row.get::<String>(0)?,
            row.get::<i64>(1)?,
            total.as_deref().unwrap_or("NULL")
        );
    }

    // 5. Typed values back: the amount and date as their exact text, paid as a bool.
    let mut recent =
        db.prepare("SELECT id, amount, placed, paid FROM orders WHERE placed >= ? ORDER BY id")?;
    for row in recent.query(params![Value::Date("2026-12-02".into())])? {
        let row = row?;
        println!(
            "order {} {} {} {}",
            row.get::<i64>(0)?,
            row.get::<String>(1)?,
            row.get::<String>(2)?,
            row.get::<bool>(3)?
        );
    }

    // 6. An update.
    let changed = db
        .prepare("UPDATE orders SET paid = TRUE WHERE NOT paid")?
        .execute(params![])?;
    println!("marked {changed} orders paid");

    // 7. An error, expected this time.
    let error = db
        .prepare("INSERT INTO orders VALUES (4, 99, 1.00, ?, FALSE)")?
        .execute(params![Value::Date("2026-12-04".into())])
        .unwrap_err();
    println!("error {}: {}", error.code_name, error.message);

    // 8. A big integer: i64 holds it exactly.
    let big = db
        .prepare("SELECT 9007199254740993")?
        .query_row(params![])?;
    println!("big {}", big.expect("a row").get::<i64>(0)?);
    Ok(())
}
