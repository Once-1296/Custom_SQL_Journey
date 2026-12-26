//! A bank ledger: money moves between accounts, and never appears or disappears.
//!
//! Each account has a balance that a CHECK constraint keeps at zero or more. A batch of transfers
//! runs in one transaction, each transfer in a savepoint: a transfer that would overdraw an
//! account fails, is rolled back to its savepoint, and the batch goes on. At the end the total
//! money is the same as at the start, however many transfers failed.
//!
//!     cargo run --release -- [TRANSFERS] [ACCOUNTS]       (default 20000 1000)

use mapsql::{params, Connection, Value};
use std::time::Instant;

fn total(db: &Connection) -> i64 {
    db.prepare("SELECT sum(balance) FROM accounts")
        .unwrap()
        .query_row(params![])
        .unwrap()
        .unwrap()
        .get::<i64>(0)
        .unwrap()
}

fn main() -> Result<(), mapsql::Error> {
    let args: Vec<i64> = std::env::args().skip(1).filter_map(|a| a.parse().ok()).collect();
    let transfers = *args.first().unwrap_or(&20000);
    let accounts = *args.get(1).unwrap_or(&1000);
    let path = std::env::current_dir().unwrap().join("ledger.db");
    let _ = std::fs::remove_file(&path);
    let db = Connection::open(&format!("file:{}", path.display()))?;
    db.exec(
        "CREATE TABLE accounts (id BIGINT PRIMARY KEY, owner TEXT NOT NULL,
                                balance BIGINT NOT NULL CHECK (balance >= 0));
         CREATE TABLE transfers (id BIGINT PRIMARY KEY, source BIGINT NOT NULL REFERENCES accounts (id),
                                 target BIGINT NOT NULL REFERENCES accounts (id), amount BIGINT NOT NULL)",
    )?;
    {
        let tx = db.transaction()?;
        let mut open = db.prepare("INSERT INTO accounts VALUES (?, ?, ?)")?;
        for id in 0..accounts {
            open.execute(&[Value::from(id), Value::from(format!("owner {id}")), Value::from(1000)])?;
        }
        tx.commit()?;
    }
    let start_total = total(&db);

    let mut debit = db.prepare("UPDATE accounts SET balance = balance - ? WHERE id = ?")?;
    let mut credit = db.prepare("UPDATE accounts SET balance = balance + ? WHERE id = ?")?;
    let mut record = db.prepare("INSERT INTO transfers VALUES (?, ?, ?, ?)")?;
    let mut seed: u64 = 1226;
    let mut next = |n: i64| {
        seed = seed.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        ((seed >> 33) % n as u64) as i64
    };
    let (mut done, mut refused) = (0, 0);
    let started = Instant::now();
    for batch in 0..(transfers + 999) / 1000 {
        let tx = db.transaction()?;
        for i in 0..1000.min(transfers - batch * 1000) {
            let id = batch * 1000 + i;
            let (source, target, amount) = (next(accounts), next(accounts), 1 + next(400));
            db.exec("SAVEPOINT transfer")?;
            let moved = debit
                .execute(&[Value::from(amount), Value::from(source)])
                .and_then(|_| credit.execute(&[Value::from(amount), Value::from(target)]))
                .and_then(|_| {
                    record.execute(&[
                        Value::from(id),
                        Value::from(source),
                        Value::from(target),
                        Value::from(amount),
                    ])
                });
            match moved {
                Ok(_) => {
                    db.exec("RELEASE transfer")?;
                    done += 1;
                }
                // The balance would go below zero: undo this transfer only.
                Err(e) if e.code_name == "ConstraintViolation" => {
                    db.exec("ROLLBACK TO transfer; RELEASE transfer")?;
                    refused += 1;
                }
                Err(e) => return Err(e),
            }
        }
        tx.commit()?;
    }
    let seconds = started.elapsed().as_secs_f64();
    let end_total = total(&db);
    println!("transfers done:    {done} ({:.0} a second, in batches of 1000)", done as f64 / seconds);
    println!("transfers refused: {refused} (would have overdrawn an account; undone, the batch went on)");
    println!("money at the start {start_total}, at the end {end_total}: {}",
             if start_total == end_total { "the same" } else { "DIFFERENT" });
    drop(debit);
    drop(credit);
    drop(record);
    drop(db);
    let _ = std::fs::remove_file(&path);
    Ok(())
}
