# Test data

Files the tests read but never change (each test copies what it opens).

| File | What it is |
|---|---|
| `part7_users.db` | A database written by Part 7 (commit `68ac2e7c`), before users had a superuser flag: the users `ada` (password `hunter2`, 1000 rounds) and `bob` (no password), and a table `kept (a BIGINT)` holding 1 and 2. Made with that commit's `mapsqld part7_users.db --password-iterations 1000`, `mapsqld part7_users.db --add-user ada` and `mapsql part7_users.db -c "CREATE USER bob; CREATE TABLE kept (a BIGINT); INSERT INTO kept VALUES (1), (2);"`. |
| `v2_0_0_shop.db` | A database written by MapSQL 2.0.0 (the release bundle's `mapsql`), whose tables have 2.0's wide records: `customers (id BIGINT PRIMARY KEY, name TEXT NOT NULL, email TEXT, city TEXT, note TEXT)` as a row layout with row groups of 64, an index `customers_city`, 200 rows of which 4 are deleted (`id % 50 = 49`), row 7's note 3,000 bytes long (an overflow chain); and `events (at BIGINT, kind TEXT) USING COLUMN` with 3 rows. `tests/unit/engine/vacuum_test.cpp` reads it as it is and after `VACUUM`. |
