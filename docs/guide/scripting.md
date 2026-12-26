# Scripting

Scripts add variables, control flow and stored routines to SQL, so logic can live next to the
data.

```sql
LET total DECIMAL(10, 2) = 0;
FOR o IN (SELECT amount FROM orders) DO
  SET total = total + o.amount;
END FOR;
IF total > 1000 THEN
  SELECT 'big spender', total;
ELSEIF total > 100 THEN
  SELECT 'regular', total;
ELSE
  SELECT 'new', total;
END IF;
```

- `LET name [TYPE] = value` declares a variable (block-scoped; top-level ones last for the
  session); `SET name = value` changes it.
- `IF ... THEN ... ELSEIF ... ELSE ... END IF`, `WHILE cond DO ... END WHILE`,
  `FOR i IN 1 TO 10 DO ... END FOR`, `FOR row IN (query) DO ... END FOR`, `BREAK`, `CONTINUE`.
- `RAISE 'message'` fails with your message; `TRY ... CATCH ... END TRY` handles errors, with
  `error_code()` and `error_message()` inside `CATCH`.

## Functions and procedures

```sql
CREATE FUNCTION with_tax(amount DECIMAL(10, 2)) RETURNS DECIMAL(10, 2) AS BEGIN
  RETURN amount * 1.2;
END;

CREATE PROCEDURE close_order(order_id BIGINT) AS BEGIN
  UPDATE orders SET status = 'closed' WHERE id = order_id;
END;

SELECT id, with_tax(amount) FROM orders;
CALL close_order(7);
```

Functions can be used in any expression and may read data but not change it; procedures may do
anything. Both are stored in the database, run with their caller's privileges, and may call each
other up to 64 calls deep. The [statements reference](../reference/statements.md#scripting) has
every rule.
