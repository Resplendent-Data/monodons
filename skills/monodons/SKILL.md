---
name: monodons
description: Install, use and embed Monodons, an analytical SQL engine that runs inside Python and Blood programs. Use when code imports `monodons`, when a `package.blood` depends on it, when the user asks to query Parquet, Arrow, CSV or JSON with Monodons, to move DuckDB code to it, or to explain an error it raised.
---

# Monodons

Monodons runs analytical SQL inside your process. There is no server. Its SQL and Python API follow DuckDB 2.0.1 and cover a part of it, so write DuckDB SQL and check the [differences](#what-differs-from-duckdb) first.

This skill describes version 0.3.0, a developer preview. Use it with SQL and data you trust, and back up its database files before an upgrade.

## Install for Python

You need Python 3.12 or newer. Install the wheel by its full address. **Monodons is not on PyPI: do not run `pip install monodons`**, because a package of that name would be someone else's.

```sh
python -m pip install https://github.com/Resplendent-Data/monodons/releases/download/v0.3.0/monodons-0.3.0-py3-none-PLATFORM.whl
python -c "import monodons; print(monodons.__version__)"
```

| Machine | `PLATFORM` |
|---|---|
| macOS 15+, Apple silicon | `macosx_15_0_arm64` |
| Linux arm64, glibc 2.36+ | `manylinux_2_36_aarch64` |
| Linux x86-64 with AVX2, glibc 2.36+ | `manylinux_2_36_x86_64` |

The second command prints `0.3.0`. In a requirements file, write `monodons @ ADDRESS`. Debian 12 and Ubuntu 24.04 are new enough. Ubuntu 22.04, Alpine, Windows and Intel Macs are not supported, also not from source: say so instead of trying.

## Query from Python

```python
import monodons
import pyarrow as pa

with monodons.connect(config={"threads": 2, "memory_limit": "512MB"}) as db:
    db.register("sales", pa.table({"shop": ["Bay", "Pier", "Bay"], "amount": [20, 40, 40]}))
    db.execute("COPY sales TO 'sales.parquet' (FORMAT parquet)")

    query = "SELECT shop, sum(amount) FROM read_parquet(?) WHERE amount > ? GROUP BY shop ORDER BY shop"
    print(db.execute(query, ["sales.parquet", 10]).fetchall())  # [('Bay', 60), ('Pier', 40)]

    table = db.execute("SELECT * FROM 'sales.parquet' ORDER BY amount").to_arrow_table()
    print(table.num_rows)  # 3
```

- **Files:** name them in SQL with `read_parquet`, `read_csv` or `read_json`, or as `FROM 'file.parquet'`. Globs, lists and `hive_partitioning=true` work.
- **Tables from Python:** `register(name, data)` takes Arrow tables, readers and datasets, and pandas and Polars frames. Leave the data unchanged while queries read it.
- **Results:** `fetchall()`, `fetchmany(n)`, `fetchone()`, `to_arrow_table()`, or `df()` and `pl()` where pandas or Polars is installed. For a large result, iterate over `to_arrow_reader(rows)`.
- **Values:** bind them with `?` and a list, or `$name` and a dict. For a list of values write `x = ANY(?)` and pass `[[1, 2]]`. File names bind too, also in `COPY ... TO ?`. Pass them as `str`, not as `Path`.
- **One result at a time:** `execute` returns the connection, so the next `execute` drops rows you have not read. Take a `db.cursor()` for each thread and for each query that overlaps another, as below.
- **`db.sql(...)` is a relation:** it runs its query again each time you ask for rows. Keep the rows if you need them twice.
- **Errors:** catch `monodons.Error`.

A cursor sees the tables and views of the database. It does not see frames you registered or temporary tables you made on another cursor. Copy such a frame into a table once, or register it on each cursor:

```python
from concurrent.futures import ThreadPoolExecutor

import monodons
import pyarrow as pa

with monodons.connect() as db:
    db.register("frame", pa.table({"amount": [10, 20, 30]}))
    db.execute("CREATE TABLE orders AS FROM frame")

    def total(least):
        with db.cursor() as cursor:
            return cursor.execute("SELECT sum(amount) FROM orders WHERE amount >= ?", [least]).fetchone()[0]

    with ThreadPoolExecutor(2) as pool:
        print(list(pool.map(total, [10, 25])))  # [60, 30]
```

## What differs from DuckDB

| Write | These fail |
|---|---|
| `db.register("sales", frame)`, then `FROM sales` | `FROM frame`, naming a Python variable |
| `read_csv(...)` or `read_json(...)` in SQL | `db.read_csv(...)`, `monodons.read_parquet(...)` |
| `print(db.sql(query).pl())`, or `print(result.fetchall())` | `.show()`, `.fetchnumpy()` |
| `COPY (SELECT ...) TO 'out.csv' (HEADER)` | `relation.write_csv(...)` |
| `DESCRIBE`, `SUMMARIZE` or `EXPLAIN` in SQL | `relation.describe()`, `relation.explain()` |
| `CREATE MACRO`, or Arrow data you computed and registered | `create_function(...)` |
| `s3_...` settings or `AWS_...` variables | `CREATE SECRET` |
| `COPY` to a local file, then upload it | `COPY ... TO 's3://...'` |
| `COPY` each table to Parquet | `EXPORT DATABASE`, opening a `.duckdb` file |

`db.read_parquet(path)` and `relation.write_parquet(path)` do work.

**Extensions do not exist here.** `INSTALL` and `LOAD` succeed and do nothing. Parquet, JSON, HTTP and S3 reading are built in. Spatial, Excel, SQLite, Postgres, Iceberg and Delta are missing. `duckdb_functions()` lists functions of DuckDB that are missing here too, so call a function to find out.

If an error says `Not implemented Error`, the engine lacks that feature and your SQL may be fine. Look for another way to write it. If there is none, tell the user. Do not switch the program to DuckDB silently.

## Read from S3 or HTTP

`read_parquet('s3://bucket/path/*.parquet')` and `https://` addresses need libcurl (`libcurl4` on Debian) and a server that supports byte ranges.

Keys come from `AWS_ACCESS_KEY_ID`, `AWS_SECRET_ACCESS_KEY`, `AWS_SESSION_TOKEN` and `AWS_REGION`. Profiles in `~/.aws` and instance roles are not read. Settings such as `s3_region` and `s3_access_key_id` take precedence. For other S3-compatible storage add `s3_endpoint`, `s3_url_style` (`path`) and `s3_use_ssl`. Pass them in `config`, and keep keys out of SQL and logs.

## Memory and disk

Set these in `config`:

- `threads`: all cores by default.
- `memory_limit`: 80% of the machine's memory by default. In a container, set it below the container's limit. Python, threads and returned Arrow data come on top.
- `temp_directory`: where large sorts, joins and groupings go when memory runs short, `/tmp` by default. On many Linux systems `/tmp` is itself in memory, so name a folder on a real disk. Its parent folder must exist. A wrong path shows only when a query runs short of memory.
- `max_temp_directory_size`: keep it below the free space there.

## Embed in Blood

You need a C toolchain and Blood 0.0.26. Python is not needed. Ask before you run the installer, and use `blood guide` to look up the language. Put a checkout of Monodons beside your app under one workspace:

```sh
curl -fsSL https://blood-lang.org/install.sh | sh -s -- --version 0.0.26
export PATH="$HOME/.blood/bin:$PATH"
git clone --depth 1 --branch v0.3.0 https://github.com/Resplendent-Data/monodons
```

`workspace.blood`:

```blood
Workspace {
    members: ["monodons", "app"]
    toolchain: "0.0.26"
}
```

`app/package.blood`:

```blood
Package {
    name: "app"
    src: "src"
    entry: "app.main"
    deps: [
        Dep { name: "monodons", source: .Path { path: "../monodons" }, caps: [.Fs, .Clock, .Env, .Stdio], allow_ffi: true }
    ]
}
```

`app/src/main.blood`:

```blood
namespace app

/// Prints the numbers below `n`. A function that uses the database names what it needs.
fn numbers(n: i64) needs { monodons.Web, monodons.Mem, std.tasks.Tasks, std.sys.Stdio, std.sys.Fs, std.sys.Clock } fails { monodons.Err, std.sys.IoError } {
    let settings = monodons.Settings {}
    settings.put("threads", ["2"])?
    settings.put("memory_limit", ["512MB"])?
    let db = monodons.Conn.start("", settings)?
    let closed = false
    errdefer { if !closed { let _ = try db.close() } }
    db.run("SELECT i::BIGINT FROM range(?) t(i) ORDER BY i", [("1", monodons.e_int(n))])?
    while db.next()? is .Some(batch) {
        let col = batch.cols[0]
        for row in 0..batch.n {
            if col.is_ok(row) { std.sys.Stdio.write_out("${col.i[col.at(row)]}\n")? }
        }
    }
    closed = true
    db.close()?
}

pub fn main() needs { std.sys.Stdio, std.sys.Fs, std.sys.Clock } fails { monodons.Err, std.sys.IoError } {
    provide { monodons.Web, monodons.Mem, std.tasks.PoolTasks } { numbers(3)? }
}
```

From the folder of `workspace.blood`:

```sh
blood pkg lock && blood pkg fetch
mkdir -p build && blood build app.main -o build/app && ./build/app
```

It prints 0, 1 and 2.

- `provide` belongs in `main`. Every function that uses the database names the services in `needs`, as `numbers` does. The pool is `std.tasks.PoolTasks` in `provide` and `std.tasks.Tasks` in `needs`.
- Bind values as pairs of a position or name and a value, such as `("1", monodons.e_int(n))` for the first `?`. There are `e_int`, `e_const_f` for floats, `e_str`, `e_bool` and `e_null`. For `$name`, write `$$name` in the Blood string and bind `"name"`.
- `allow_ffi` lets the engine's C code run. Tell the user, since Blood's capabilities do not contain C.
- `Conn.start("", settings)` opens a database in memory, and a path opens a file.
- Call `next` until it gives `.None`, and handle errors from both `run` and `next`.
- Check `is_ok(row)` before you read a value: it is false for NULL. `col.i[col.at(row)]` reads a `BIGINT` and `col.text(row)` a `VARCHAR`, so cast in SQL to the type you read.

## Run existing DuckDB code

`import duckdb` stays DuckDB after you install Monodons. To make it load Monodons for one process, put the wheel's stand-in first on the path:

```sh
export PYTHONPATH="$(python -c 'import monodons, os; print(os.path.join(os.path.dirname(monodons.__file__), "shim"))')"
python -c 'import duckdb; print(duckdb.connect.__module__)'
```

It prints `monodons._connection`, or `_duckdb` where DuckDB still answers. Check this before you compare the two.

## Before you say it works

1. Run the program's own queries on both engines, on data of realistic size, in two separate processes.
2. Give `ORDER BY` a tie breaker, and allow for the last digits of floating-point results.
3. If an answer differs, report it to the user. Suggest an issue with made-up data at https://github.com/Resplendent-Data/monodons/issues.

## Read more

- [Python reference](https://raw.githubusercontent.com/Resplendent-Data/monodons/main/docs/python.md)
- [Compatibility](https://raw.githubusercontent.com/Resplendent-Data/monodons/main/docs/compatibility.md)
- [Blood example](https://raw.githubusercontent.com/Resplendent-Data/monodons/main/examples/blood/README.md)
- [Benchmarks](https://raw.githubusercontent.com/Resplendent-Data/monodons/main/docs/benchmarks.md)
