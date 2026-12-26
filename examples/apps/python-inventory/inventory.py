"""A small inventory service: products, stock and orders, on any DB-API 2.0 connection.

The same code runs on MapSQL and on Python's sqlite3, which is what load_test.py compares. An
order is one transaction: it checks the stock, records the order and its lines, and takes the
stock, so a failed order (not enough stock) leaves nothing behind.
"""

CATEGORIES = ["books", "games", "garden", "kitchen", "music", "office", "sports", "toys"]


class OutOfStock(Exception):
    pass


class Inventory:
    def __init__(self, db, report_layout=""):
        """`db` is a DB-API connection with autocommit off. `report_layout` ends the CREATE TABLE
        of the order lines, which reports scan (for MapSQL, " USING COLUMN")."""
        self.db = db
        self.report_layout = report_layout

    def create_schema(self):
        cursor = self.db.cursor()
        cursor.execute("CREATE TABLE products (id BIGINT PRIMARY KEY, name TEXT NOT NULL,"
                       " category TEXT NOT NULL, price_cents BIGINT NOT NULL,"
                       " stock BIGINT NOT NULL CHECK (stock >= 0))")
        cursor.execute("CREATE TABLE orders (id BIGINT PRIMARY KEY, customer BIGINT NOT NULL,"
                       " placed BIGINT NOT NULL)")
        cursor.execute("CREATE TABLE order_lines (order_id BIGINT NOT NULL, product BIGINT NOT NULL,"
                       " category TEXT NOT NULL, quantity BIGINT NOT NULL,"
                       " amount_cents BIGINT NOT NULL)" + self.report_layout)
        cursor.execute("CREATE INDEX order_lines_order ON order_lines (order_id)")
        self.db.commit()

    def add_products(self, count, rng):
        cursor = self.db.cursor()
        cursor.executemany(
            "INSERT INTO products VALUES (?, ?, ?, ?, ?)",
            [(i, f"product {i}", CATEGORIES[i % len(CATEGORIES)], 100 + rng.randrange(10000),
              50 + rng.randrange(200)) for i in range(count)])
        self.db.commit()

    def place_order(self, order_id, customer, items, placed):
        """`items` is a list of (product, quantity). Raises OutOfStock, changing nothing, if a
        product hasn't enough."""
        cursor = self.db.cursor()
        try:
            cursor.execute("INSERT INTO orders VALUES (?, ?, ?)", (order_id, customer, placed))
            for product, quantity in items:
                cursor.execute("SELECT price_cents, stock, category FROM products WHERE id = ?",
                               (product,))
                price, stock, category = cursor.fetchone()
                if stock < quantity:
                    raise OutOfStock(f"product {product} has {stock}, not {quantity}")
                cursor.execute("UPDATE products SET stock = stock - ? WHERE id = ?",
                               (quantity, product))
                cursor.execute("INSERT INTO order_lines VALUES (?, ?, ?, ?, ?)",
                               (order_id, product, category, quantity, price * quantity))
            self.db.commit()
        except BaseException:
            self.db.rollback()
            raise

    def restock(self, product, quantity):
        self.db.cursor().execute("UPDATE products SET stock = stock + ? WHERE id = ?",
                                 (quantity, product))
        self.db.commit()

    def order_total(self, order_id):
        cursor = self.db.cursor()
        cursor.execute("SELECT sum(amount_cents) FROM order_lines WHERE order_id = ?", (order_id,))
        return cursor.fetchone()[0]

    def low_stock(self, below):
        cursor = self.db.cursor()
        cursor.execute("SELECT id, stock FROM products WHERE stock < ? ORDER BY stock, id LIMIT 10",
                       (below,))
        return cursor.fetchall()

    def sales_report(self):
        """Revenue and units by category, over every order line: what a dashboard shows."""
        cursor = self.db.cursor()
        cursor.execute("SELECT category, count(*), sum(quantity), sum(amount_cents)"
                       " FROM order_lines GROUP BY category ORDER BY category")
        rows = cursor.fetchall()
        self.db.commit()  # end the read's transaction
        return rows
