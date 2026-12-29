"""Run with an installed wheel or with PYTHONPATH=python and a local build."""
import tempfile
from pathlib import Path

import monodons
import pyarrow as pa


def main():
    if not __debug__:
        raise SystemExit("Run preview checks without Python optimization")
    with tempfile.TemporaryDirectory() as folder:
        database = str(Path(folder) / "example.db")
        parquet = str(Path(folder) / "sample.parquet").replace("'", "''")
        with monodons.connect(database, config={"threads": 2, "memory_limit": "512MB"}) as db:
            assert db.execute("SELECT version()").fetchone() == (f"v{monodons.__version__}-monodons",)
            assert db.execute("SELECT ?::INTEGER + 1", [41]).fetchone() == (42,)
            # A build machine's home directory must never become a database default.
            assert db.execute("SELECT value = '' AND current_setting('secret_directory') = '' "
                              "FROM duckdb_settings() WHERE name = 'secret_directory'").fetchone() == (True,)
            db.register("input_rows", pa.table({"i": [1, 2, None, 4]}))
            db.execute("CREATE TABLE numbers AS SELECT i FROM input_rows")
            db.execute(f"COPY numbers TO '{parquet}' (FORMAT PARQUET)")
            assert db.execute(f"SELECT created_by FROM parquet_file_metadata('{parquet}')").fetchone() == (
                f"monodons version {monodons.__version__}",
            )
            values = db.execute(f"SELECT i FROM '{parquet}' ORDER BY i NULLS LAST").to_arrow_table()
            assert values.to_pydict() == {"i": [1, 2, 4, None]}
        with monodons.connect(database, read_only=True) as db:
            assert db.execute("SELECT count(*), sum(i) FROM numbers").fetchone() == (4, 7)
    print("Monodons preview OK:", monodons.__version__)


if __name__ == "__main__":
    main()
