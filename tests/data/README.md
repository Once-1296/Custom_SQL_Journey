# Test data

Files the tests read but never change (each test copies what it opens).

| File | What it is |
|---|---|
| `part7_users.db` | A database written by Part 7 (commit `68ac2e7c`), before users had a superuser flag: the users `ada` (password `hunter2`, 1000 rounds) and `bob` (no password), and a table `kept (a BIGINT)` holding 1 and 2. Made with that commit's `mapsqld part7_users.db --password-iterations 1000`, `mapsqld part7_users.db --add-user ada` and `mapsql part7_users.db -c "CREATE USER bob; CREATE TABLE kept (a BIGINT); INSERT INTO kept VALUES (1), (2);"`. |
