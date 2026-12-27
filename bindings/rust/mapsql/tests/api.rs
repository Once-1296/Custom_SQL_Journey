//! The Rust binding: its API, and how values cross between Rust and MapSQL.

use mapsql::{params, Connection, Value};

fn shop() -> Connection {
    let db = Connection::open(":memory:").unwrap();
    db.exec(
        "CREATE TABLE items (id BIGINT PRIMARY KEY, name TEXT NOT NULL, price DECIMAL(8, 2));\
         INSERT INTO items VALUES (1, 'lamp', 19.90), (2, 'desk', 120.00)",
    )
    .unwrap();
    db
}

fn round_trip(sql_type: &str, value: Value) -> Value {
    let db = Connection::open(":memory:").unwrap();
    db.exec(&format!("CREATE TABLE t (v {sql_type})")).unwrap();
    db.prepare("INSERT INTO t VALUES (?)")
        .unwrap()
        .execute(&[value])
        .unwrap();
    let row = db
        .prepare("SELECT v FROM t")
        .unwrap()
        .query_row(params![])
        .unwrap()
        .unwrap();
    row.get::<Value>(0).unwrap()
}

#[test]
fn values_cross_unchanged() {
    let cases = [
        ("BOOLEAN", Value::Bool(true)),
        ("BIGINT", Value::Int(9_007_199_254_740_993)),
        ("DOUBLE", Value::Double(0.1)),
        ("TEXT", Value::Text("Zoë 🐘 a\0b".into())),
        ("BLOB", Value::Blob(vec![0, 255])),
        ("DECIMAL(10, 2)", Value::Decimal("12.30".into())),
        ("DATE", Value::Date("2026-12-24".into())),
        ("TIME", Value::Time("07:05:00.5".into())),
        ("TIMESTAMP", Value::Timestamp("2026-12-24 18:30:00".into())),
        ("TEXT", Value::Null),
    ];
    for (sql_type, value) in cases {
        assert_eq!(round_trip(sql_type, value.clone()), value, "{sql_type}");
    }
}

#[test]
fn rows_read_as_rust_types() {
    let db = shop();
    let mut statement = db
        .prepare("SELECT id, name, price FROM items ORDER BY id")
        .unwrap();
    let rows: Vec<(i64, String, String)> = statement
        .query(params![])
        .unwrap()
        .map(|row| {
            let row = row.unwrap();
            (
                row.get(0).unwrap(),
                row.get(1).unwrap(),
                row.get_named("price").unwrap(),
            )
        })
        .collect();
    assert_eq!(
        rows,
        [
            (1, "lamp".into(), "19.90".into()),
            (2, "desk".into(), "120.00".into())
        ]
    );
    assert_eq!(statement.column_names(), ["id", "name", "price"]);
    assert_eq!(statement.column_type(2).as_deref(), Some("DECIMAL(8, 2)"));
}

#[test]
fn nulls_read_as_options() {
    let db = shop();
    let row = db
        .prepare("SELECT NULL, 1")
        .unwrap()
        .query_row(params![])
        .unwrap()
        .unwrap();
    assert_eq!(row.get::<Option<i64>>(0).unwrap(), None);
    assert_eq!(row.get::<Option<i64>>(1).unwrap(), Some(1));
    assert_eq!(row.get::<i64>(0).unwrap_err().code_name, "InvalidArgument");
}

#[test]
fn parameters_in_order_or_by_name() {
    let db = shop();
    let mut find = db.prepare("SELECT name FROM items WHERE id = :id").unwrap();
    find.bind_name(":id", 2).unwrap();
    let row = find.query_row(params![]).unwrap().unwrap();
    assert_eq!(row.get::<String>(0).unwrap(), "desk");
    assert_eq!(
        find.bind_name(":nope", 1).err().unwrap().message,
        "the statement has no parameter :nope"
    );
    let mut two = db.prepare("SELECT ?, ?").unwrap();
    assert_eq!(
        two.query_row(params![1]).unwrap_err().message,
        "the statement has 2 parameters, but 1 values were given"
    );
    let row = two
        .query_row(params![Some(3), None::<i64>])
        .unwrap()
        .unwrap();
    assert_eq!(row.values(), [Value::Int(3), Value::Null]);
}

#[test]
fn execute_reports_the_rows_changed() {
    let db = shop();
    assert_eq!(
        db.prepare("UPDATE items SET price = price + 1")
            .unwrap()
            .execute(params![])
            .unwrap(),
        2
    );
    assert_eq!(
        db.prepare("CREATE TABLE other (a BIGINT)")
            .unwrap()
            .execute(params![])
            .unwrap(),
        -1
    );
    assert_eq!(db.changes(), 2);
    let mut insert = db.prepare("INSERT INTO other VALUES (?)").unwrap();
    for n in 0..3 {
        assert_eq!(insert.execute(params![n]).unwrap(), 1);
    }
}

#[test]
fn errors_carry_code_name_and_offset() {
    let db = shop();
    let error = db
        .prepare("SELECT nope FROM items")
        .unwrap()
        .query(params![])
        .err()
        .unwrap();
    assert_eq!(error.message, "there is no column nope");
    assert_eq!(error.code_name, "NotFound");
    assert_eq!(error.offset, 7);
    assert_eq!(
        db.exec("INSERT INTO items VALUES (1, 'again', 1)")
            .unwrap_err()
            .code_name,
        "ConstraintViolation"
    );
    assert_eq!(
        Connection::open("mapsql://nobody").err().unwrap().code_name,
        "InvalidArgument"
    );
}

#[test]
fn data_survives_reopening() {
    let path = std::env::temp_dir().join(format!("mapsql_rust_{}.db", std::process::id()));
    let uri = format!("file:{}", path.display());
    let _ = std::fs::remove_file(&path);
    Connection::open(&uri)
        .unwrap()
        .exec("CREATE TABLE kept (a BIGINT); INSERT INTO kept VALUES (7)")
        .unwrap();
    let db = Connection::open(&uri).unwrap();
    let row = db
        .prepare("SELECT a FROM kept")
        .unwrap()
        .query_row(params![])
        .unwrap()
        .unwrap();
    assert_eq!(row.get::<i64>(0).unwrap(), 7);
    drop(db);
    let _ = std::fs::remove_file(&path);
}

// The C API takes lengths as int, so a longer value is refused rather than cut. The vector is
// never written, so its zeroed pages cost address space only.
#[test]
fn a_value_over_2_gib_is_refused() {
    let db = Connection::open(":memory:").unwrap();
    let mut statement = db.prepare("SELECT ?").unwrap();
    let error = statement
        .bind(1, Value::Blob(vec![0u8; 1 << 31]))
        .err()
        .unwrap();
    assert_eq!(error.code_name, "DataError");
    assert_eq!(
        error.message,
        "a value longer than 2147483647 bytes can't be bound"
    );
}

fn count(db: &Connection) -> i64 {
    db.prepare("SELECT count(*) FROM items")
        .unwrap()
        .query_row(params![])
        .unwrap()
        .unwrap()
        .get::<i64>(0)
        .unwrap()
}

fn names(db: &Connection) -> Vec<String> {
    let mut query = db.prepare("SELECT name FROM items ORDER BY id").unwrap();
    let rows = query.query(params![]).unwrap();
    rows.map(|row| row.unwrap().get::<String>(0).unwrap())
        .collect()
}

#[test]
fn a_batch_runs_every_row_as_one_statement() {
    let db = shop();
    let mut insert = db.prepare("INSERT INTO items VALUES (?, ?, ?)").unwrap();
    insert
        .add_batch(params![3, "chair", Value::Decimal("45.00".into())])
        .unwrap()
        .add_batch(params![4, "shelf", 80])
        .unwrap();
    assert_eq!(insert.run_batch().unwrap(), 2);
    assert_eq!(names(&db), ["lamp", "desk", "chair", "shelf"]);
    // An empty batch runs nothing.
    assert_eq!(insert.run_batch().unwrap(), 0);
}

#[test]
fn a_batch_with_a_failing_row_changes_nothing() {
    let db = shop();
    let mut insert = db.prepare("INSERT INTO items VALUES (?, ?, 1)").unwrap();
    insert.add_batch(params![3, "chair"]).unwrap();
    insert.add_batch(params![1, "a second lamp"]).unwrap();
    let error = insert.run_batch().unwrap_err();
    assert_eq!(error.code_name, "ConstraintViolation");
    assert_eq!(count(&db), 2);
    // The batch was emptied: running it again changes nothing.
    assert_eq!(insert.run_batch().unwrap(), 0);
}

#[test]
fn running_a_statement_drops_a_batch_not_yet_run() {
    let db = shop();
    let mut insert = db.prepare("INSERT INTO items VALUES (?, ?, 1)").unwrap();
    insert.add_batch(params![3, "chair"]).unwrap();
    assert!(insert.add_batch(params![4]).is_err()); // too few values
    insert.execute(params![5, "rug"]).unwrap();
    assert_eq!(insert.run_batch().unwrap(), 0);
    assert_eq!(names(&db), ["lamp", "desk", "rug"]);
}

#[test]
fn a_transaction_rolls_back_unless_committed() {
    let db = shop();
    {
        let _tx = db.transaction().unwrap();
        db.exec("DELETE FROM items").unwrap();
        assert!(db.in_transaction());
        assert_eq!(count(&db), 0);
    } // dropped: rolled back
    assert!(!db.in_transaction());
    assert_eq!(count(&db), 2);
    let tx = db.transaction().unwrap();
    db.exec("DELETE FROM items WHERE id = 1").unwrap();
    tx.commit().unwrap();
    assert_eq!(count(&db), 1);
    let tx = db.transaction().unwrap();
    db.exec("DELETE FROM items").unwrap();
    tx.rollback().unwrap();
    assert_eq!(count(&db), 1);
}
