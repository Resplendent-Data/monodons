# Monodons

![The Monodons narwhal](site/mark.svg)

Monodons is an embedded analytical SQL engine written in [Blood](https://github.com/anomalyco/blood). Use it to query Parquet or Arrow in Python, or link it into a Blood application. It targets a subset of DuckDB 2.0.1 SQL and the DuckDB Python interface.

**Developer preview.** Run trusted SQL on trusted data. The compiler is pre-alpha. Back up persistent databases before trying a new build. Monodons is independent of DuckDB and the `narwhals` Python dataframe library.

[monodons.com](https://monodons.com) · [Python recipes](examples/python/recipes.py) · [Python API](docs/python.md) · [Blood example](examples/blood/README.md) · [Compatibility](docs/compatibility.md) · [Benchmarks](docs/benchmarks.md) · [Agent index](site/llms.txt) · [JSON index](docs/index.json)

## Use it with a coding agent

Paste this into your agent:

```text
Set up Monodons from https://github.com/Resplendent-Data/monodons and read its skill.
```

The [skill](skills/monodons/SKILL.md) is one file. It covers installation, queries, embedding in Blood and the differences from DuckDB. To add it to a project for Claude Code, Codex, Cursor, OpenCode and others:

```sh
npx skills add Resplendent-Data/monodons
```

## Install a wheel

The [0.3.0 release](https://github.com/Resplendent-Data/monodons/releases/tag/v0.3.0) has a wheel for each supported platform, and their checksums in `SHA256SUMS`. On Apple silicon with macOS 15 or newer, in a virtual environment with Python 3.12 or newer:

```sh
python -m pip install https://github.com/Resplendent-Data/monodons/releases/download/v0.3.0/monodons-0.3.0-py3-none-macosx_15_0_arm64.whl
```

On Linux with glibc 2.36 or newer, end the address with `manylinux_2_36_aarch64.whl` for arm64 or `manylinux_2_36_x86_64.whl` for x86-64-v3 (AVX2). Monodons is not on PyPI, so use the full address. `import monodons` works directly, and `import duckdb` stays DuckDB.

## Python from source

Targets: Python 3.12+, macOS 15+ on Apple silicon, Linux glibc 2.36+ on arm64 or x86-64-v3 (AVX2). On macOS, install the Xcode command line tools. On Debian 12, install `clang-19`, `lld-19`, `libcurl4-openssl-dev`, `git`, `curl` and `tzdata`, and put `/usr/lib/llvm-19/bin` first on `PATH`. Then install the pinned Blood compiler:

```sh
curl -fsSL https://blood-lang.org/install.sh | sh -s -- --version 0.0.26
export PATH="$HOME/.blood/bin:$PATH"
```

Clone the repository and run everything from its root, in a fresh virtual environment:

```sh
git clone https://github.com/Resplendent-Data/monodons
cd monodons
blood pkg fetch
python3 -m venv .venv
.venv/bin/python -m pip install .
.venv/bin/python -I tests/preview.py
.venv/bin/python tools/preview.py
.venv/bin/python -I examples/python/recipes.py
```

Expected: `Monodons preview OK:` followed by the version. The first check imports the installed package, the second checks the local build. After editing the engine, `sh tools/py.sh` rebuilds the native library in `build/`; set `PYTHONPATH=python` to use those changes before reinstalling. Editable installs and source distributions are not supported yet: install from a checkout.

```sh
.venv/bin/python - <<'PY'
import monodons
import pyarrow as pa

with monodons.connect(config={"threads": 2, "memory_limit": "512MB"}) as db:
    db.register("sales", pa.table({"amount": [10, 25, 40]}))
    print(db.execute("SELECT sum(amount) FROM sales WHERE amount > ?", [10]).fetchone())
PY
```

Expected: `(65,)`. For a local file, use `db.execute("SELECT * FROM read_parquet('sales.parquet') LIMIT 10").to_arrow_table()`. Bind values with `?`. Close the connection after consuming results.

## Build a wheel

To build and install your own on Apple silicon, after the source build above:

```sh
.venv/bin/python tools/wheel.py build/libmonodons.dylib macos-arm64
.venv/bin/python -m pip install build/wheels/monodons-*-macosx_15_0_arm64.whl
.venv/bin/python -I tests/preview.py
```

On Linux use `build/libmonodons.so` and `linux-amd64` or `linux-arm64`. Build distribution wheels on the target glibc baseline.

### Run existing DuckDB code

The wheel includes a stand-in for the `duckdb` module. It does nothing until you put its folder first on the path:

```sh
export PYTHONPATH="$(.venv/bin/python -c 'import monodons, os; print(os.path.join(os.path.dirname(monodons.__file__), "shim"))')"
.venv/bin/python -c 'import duckdb; print(duckdb.connect.__module__)'
```

Expected: `monodons._connection`. With `PYTHONPATH` unset, the same check prints `_duckdb`. Check which engine answers before comparing results.

## Blood

See the [example application](examples/blood/README.md). It uses a separate package in the workspace and needs no Python environment.

## Differential tests

```sh
.venv/bin/python -m pip install duckdb==2.0.1 polars==2.2.0 pyarrow==27.0.0 pytz
.venv/bin/python tools/preview.py --full
```

This runs the smoke test, 700 generated Python API walks, 40 Arrow layouts and 84 Parquet file checks. Each sweep reports its own comparisons. Inspect known differences, one-sided refusals and errors separately. The checks cover synthetic data and do not establish complete compatibility.

## Operating limits

- `memory_limit` controls the database's budget. Allow extra memory for threads, the host process, Arrow results and file mappings. A process can exceed this setting. Give spills a disk-backed temporary directory and set `max_temp_directory_size` below the available disk budget.
- SQL can read and write files and contact remote services. Use process isolation for workloads that require a trust boundary. Database files can retain deleted values.
- Use `tzdata` for named time zones and `libcurl` for remote reads. A missing native library usually means the build failed or the interpreter is loading a different package. Inspect `monodons.__file__` and unset `MONODONS_LIB` when testing a normal build.
- This is an independent implementation. SQL features, Python methods, error messages, floating-point results, hashes and the order of tied rows can differ. Monodons database files use their own format. Use Parquet for interchange.

## License

[Apache 2.0](LICENSE). See [NOTICE](NOTICE) for third-party terms.
