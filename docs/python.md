# Python reference

After [installation](../README.md), run `.venv/bin/python -I examples/python/recipes.py` from the repository root. It uses a temporary directory and prints `Arrow, Parquet and transaction examples passed`. The [source](../examples/python/recipes.py) contains the complete queries and expected answers.

## Open a database

`monodons.connect(database=":memory:", read_only=False, config=None)` returns a connection. Use `with` to close it even if a query fails. A file path opens a Monodons database. Set `read_only=True` to open an existing file for reading. This setting alone does not restrict access to other files or the network.

```python
import monodons

with monodons.connect(config={"threads": 2, "memory_limit": "512MB"}) as db:
    result = db.execute("SELECT i FROM range(5) t(i) WHERE i > ? ORDER BY i", [1])
    print(result.fetchmany(2))  # [(2,), (3,)]
    print(result.fetchall())    # [(4,)]
```

`execute(query, parameters=None)` runs SQL on that connection. Bind values with `?` and a sequence, or `$name` and a mapping. Placeholders cannot supply column names. `executemany(query, parameters)` repeats a statement. For an atomic set of changes use `begin()`, `commit()` and `rollback()` as in the recipes. The module-level `execute` and `sql` share a default connection; prefer explicit connections when work must stay separate.

## Choose a result

- `fetchone()` returns a tuple, or `None` at end. `fetchmany(size)` and `fetchall()` return lists of remaining rows. Python `None` represents SQL NULL.
- `to_arrow_table()` materializes the remaining result. `to_arrow_reader(batch_size)` provides batches for incremental consumption. Keep the connection open, handle errors while iterating, and close the reader before another statement. Batching limits output at a time; a sort or join may still need all its input.
- `sql(query, params=None)` can return a relation for a query. Call `fetchall()`, `to_arrow_table()` or `.pl()` on the relation to obtain data. Install Polars separately for `.pl()`. Use `execute` for changes.
- `register(name, data)` makes an Arrow table available to SQL. Keep its buffers valid and unchanged until all reads finish. `unregister(name)` removes the registration. Use `cursor()` for a separate cursor. It sees tables and views, but not data registered or temporary tables made on another cursor. Finish outstanding reads before closing the database. `interrupt()` requests cancellation; allow the running call to return or raise.

## Troubleshooting

**Unexpected engine.** Print `monodons.__file__`, `monodons.__version__` and, when using DuckDB, `duckdb.connect.__module__`. Take `monodons/shim` off `PYTHONPATH` before starting a comparison. The compatibility module reports DuckDB's version. Run the smoke test with `-I` outside the source import path.

**Library cannot load.** Check processor and OS support, then unset `MONODONS_LIB`. Rebuild with `sh tools/py.sh` and reinstall with `.venv/bin/python -m pip install --force-reinstall --no-deps .` if the installed copy is stale. On Linux arm64 use Clang 19. Install `tzdata` for named zones, and OpenSSL 3 (`libssl3`) with `ca-certificates` for remote reads on Linux.

**Out of memory.** Limit threads, project fewer columns and consume results in batches. Use a disk-backed `temp_directory` with free space, in a folder that exists, and set `max_temp_directory_size`. A memory-backed temporary folder consumes RAM. Budget separately for returned data, the interpreter, native libraries and other connections.
