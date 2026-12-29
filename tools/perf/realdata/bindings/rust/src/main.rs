//! The bindings benchmark in Rust: MapSQL's crate against rusqlite.
//!
//!     bindings-bench mapsql|sqlite DB SPEC
//!
//! SPEC and the output as bench.py's.

use std::time::{Duration, Instant};

struct Query {
    name: String,
    values: Vec<Option<i64>>,
    transaction: bool,
    sql: String,
}

fn read_spec(path: &str) -> Vec<Query> {
    std::fs::read_to_string(path)
        .expect("the spec")
        .lines()
        .filter(|line| !line.is_empty())
        .map(|line| {
            let fields: Vec<&str> = line.splitn(4, '\t').collect();
            let values = if fields[1] == "-" {
                vec![None]
            } else {
                std::fs::read_to_string(fields[1])
                    .expect("the parameters")
                    .split_whitespace()
                    .map(|v| Some(v.parse().expect("an integer")))
                    .collect()
            };
            Query {
                name: fields[0].to_string(),
                values,
                transaction: fields[2] == "1",
                sql: fields[3].to_string(),
            }
        })
        .collect()
}

// One pass of `query`: (rows, the sum of their first column).
fn pass_mapsql(db: &mapsql::Connection, query: &Query) -> (i64, i64) {
    let mut statement = db.prepare(&query.sql).expect("prepare");
    let (mut rows, mut checksum) = (0, 0);
    if query.transaction {
        db.exec("BEGIN").expect("BEGIN");
    }
    for value in &query.values {
        let values: Vec<mapsql::Value> = value.iter().map(|v| mapsql::Value::Int(*v)).collect();
        for row in statement.query(&values).expect("query") {
            let row = row.expect("row");
            rows += 1;
            if let Some(mapsql::Value::Int(first)) = row.values().first() {
                checksum += first;
            }
        }
    }
    if query.transaction {
        db.exec("COMMIT").expect("COMMIT");
    }
    (rows, checksum)
}

fn pass_sqlite(db: &rusqlite::Connection, query: &Query) -> (i64, i64) {
    let mut statement = db.prepare_cached(&query.sql).expect("prepare");
    let columns = statement.column_count();
    let (mut rows, mut checksum) = (0, 0);
    if query.transaction {
        db.execute_batch("BEGIN").expect("BEGIN");
    }
    for value in &query.values {
        let params: Vec<i64> = value.iter().copied().collect();
        let mut found = statement.query(rusqlite::params_from_iter(params)).expect("query");
        while let Some(row) = found.next().expect("row") {
            // Every value copied out, as MapSQL's Row does.
            let values: Vec<rusqlite::types::Value> =
                (0..columns).map(|c| row.get(c).expect("value")).collect();
            rows += 1;
            if let Some(rusqlite::types::Value::Integer(first)) = values.first() {
                checksum += first;
            }
        }
    }
    if query.transaction {
        db.execute_batch("COMMIT").expect("COMMIT");
    }
    (rows, checksum)
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let (store, path, spec) = (&args[1], &args[2], &args[3]);
    let mapsql_db = (store == "mapsql").then(|| mapsql::Connection::open(path).expect("open"));
    let sqlite_db = (store == "sqlite").then(|| rusqlite::Connection::open(path).expect("open"));
    for query in read_spec(spec) {
        let mut best = Duration::MAX;
        let mut result = (0, 0);
        for _ in 0..3 {
            let start = Instant::now();
            result = match (&mapsql_db, &sqlite_db) {
                (Some(db), _) => pass_mapsql(db, &query),
                (_, Some(db)) => pass_sqlite(db, &query),
                _ => unreachable!(),
            };
            best = best.min(start.elapsed());
        }
        println!("{}\t{:.6}\t{}\t{}", query.name, best.as_secs_f64(), result.0, result.1);
    }
}
