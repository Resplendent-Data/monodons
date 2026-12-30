"""Small, executable examples. Run with python -I examples/python/recipes.py after installation."""
from pathlib import Path
import tempfile

import monodons
import pyarrow as pa


def run(folder):
    with monodons.connect(config={"threads": 2, "memory_limit": "512MB"}) as db:
        # Bind data values. Use a fixed SQL identifier for the registered table.
        sales = pa.table({"shop": ["San Juan", "Ponce", "San Juan"], "amount": [12, 8, 17]})
        db.register("sales", sales)
        totals = db.execute(
            "SELECT shop, sum(amount) FROM sales WHERE amount > ? GROUP BY shop ORDER BY shop",
            [10],
        ).fetchall()
        assert totals == [("San Juan", 29)]

        # File names are values too. Bind them as text.
        output = str(folder / "sales.parquet")
        db.execute("COPY sales TO ? (FORMAT PARQUET)", [output])
        db.unregister("sales")
        result = db.execute("SELECT amount FROM read_parquet(?) ORDER BY amount", [output])
        with result.to_arrow_reader(2) as batches:
            assert [value for batch in batches for value in batch.column(0).to_pylist()] == [8, 12, 17]

    path = str(folder / "local.db")
    with monodons.connect(path) as db:
        db.execute("CREATE TABLE scores (i INTEGER)")
        db.begin()
        try:
            db.executemany("INSERT INTO scores VALUES (?)", [(7,), (8,)])
            db.commit()
        except Exception:
            db.rollback()
            raise
    with monodons.connect(path, read_only=True) as db:
        assert db.execute("SELECT sum(i) FROM scores").fetchone() == (15,)


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("Run without Python optimization")
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(tmp))
    print("Arrow, Parquet and transaction examples passed")
