"""Reproduce the Monodons preview's synthetic Parquet benchmarks, keeping every trial."""
import argparse
from datetime import datetime, timezone
from decimal import Decimal
import hashlib
from importlib.metadata import version
import json
import os
from pathlib import Path
import platform
import resource
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
# The same for every engine. pandas and Polars have no memory limit of their own.
CAP_GB = 32
DEADLINE = 120
ENGINES = ["monodons", "duckdb", "polars", "pandas"]
SQL = {
    "Filtered sum": "SELECT sum(amount) AS total FROM sales WHERE amount >= 950",
    "Group totals": "SELECT shop, sum(amount) AS total FROM sales GROUP BY shop ORDER BY shop",
    "Distinct buyers": "SELECT count(DISTINCT buyer) AS buyers FROM sales",
    "Top 50": "SELECT id, amount FROM sales ORDER BY amount DESC, id LIMIT 50",
    "Join and group": "SELECT zone, sum(amount) AS total FROM sales JOIN shops USING (shop) GROUP BY zone ORDER BY zone",
    "Latest per shop": "SELECT shop, id, amount FROM sales QUALIFY row_number() OVER (PARTITION BY shop ORDER BY id DESC) = 1 ORDER BY shop",
}


def generate(folder, n):
    """Write both tables, a million rows at a time, and return the exact answers."""
    import numpy as np
    import pyarrow as pa
    import pyarrow.parquet as pq

    # Fixed integer arithmetic keeps the inputs and exact reference results portable.
    totals, seen = np.zeros(256, np.int64), np.zeros(50021, bool)
    latest, top, filtered = {}, [], 0
    schema = pa.schema([(name, pa.int64()) for name in ("id", "shop", "amount", "buyer")])
    with pq.ParquetWriter(folder / "sales.parquet", schema, compression="zstd") as out:
        for start in range(0, n, 65536 * 16):
            i = np.arange(start, min(n, start + 65536 * 16), dtype=np.uint64)
            rand = (i * np.uint64(2654435761) + np.uint64(1013904223)) & np.uint64(0xffffffff)
            ids = i.astype(np.int64)
            shop = ((rand >> np.uint64(16)) % np.uint64(256)).astype(np.int64)
            amount = ((rand >> np.uint64(3)) % np.uint64(1000)).astype(np.int64)
            buyer = (rand % np.uint64(50021)).astype(np.int64)
            out.write_table(pa.table([ids, shop, amount, buyer], schema=schema), row_group_size=65536)
            np.add.at(totals, shop, amount)
            seen[buyer] = True
            filtered += int(amount[amount >= 950].sum())
            best = np.lexsort((ids, -amount))[:50]
            top = sorted(top + [(-int(amount[k]), int(ids[k])) for k in best])[:50]
            last = np.zeros(256, np.int64) - 1
            np.maximum.at(last, shop, np.arange(len(shop)))
            latest.update((k, (int(ids[last[k]]), int(amount[last[k]]))) for k in range(256) if last[k] >= 0)
    pq.write_table(pa.table({"shop": range(256), "zone": [i % 8 for i in range(256)]}), folder / "shops.parquet",
                   row_group_size=65536, compression="zstd")
    return {
        "Filtered sum": [[filtered]],
        "Group totals": [[k, int(totals[k])] for k in sorted(latest)],
        "Distinct buyers": [[int(seen.sum())]],
        "Top 50": [[i, -amount] for amount, i in top],
        "Join and group": [[k, int(totals[k::8].sum())] for k in range(8)],
        "Latest per shop": [[k, *latest[k]] for k in sorted(latest)],
    }


def polars_query(pl, case):
    sales = pl.scan_parquet("sales.parquet")
    amount = pl.col("amount")
    if case == "Filtered sum":
        return sales.filter(amount >= 950).select(amount.sum().alias("total"))
    if case == "Group totals":
        return sales.group_by("shop").agg(amount.sum().alias("total")).sort("shop")
    if case == "Distinct buyers":
        return sales.select(pl.col("buyer").n_unique().alias("buyers"))
    if case == "Top 50":
        return sales.select("id", "amount").sort(["amount", "id"], descending=[True, False]).head(50)
    if case == "Join and group":
        return (sales.join(pl.scan_parquet("shops.parquet"), on="shop")
                .group_by("zone").agg(amount.sum().alias("total")).sort("zone"))
    if case == "Latest per shop":
        return sales.group_by("shop").agg(pl.col("id").max(), amount.max_by("id")).sort("shop")
    raise ValueError(case)


def pandas_query(pd, case):
    def sales(*columns, **options):
        return pd.read_parquet("sales.parquet", columns=list(columns), **options)
    if case == "Filtered sum":
        return sales("amount", filters=[("amount", ">=", 950)])[["amount"]].sum().to_frame().T
    if case == "Group totals":
        return sales("shop", "amount").groupby("shop", as_index=False)["amount"].sum()
    if case == "Distinct buyers":
        return pd.DataFrame({"buyers": [sales("buyer")["buyer"].nunique()]})
    if case == "Top 50":
        return sales("id", "amount").nlargest(50, "amount", keep="all").sort_values(
            ["amount", "id"], ascending=[False, True]).head(50)
    if case == "Join and group":
        return (sales("shop", "amount").merge(pd.read_parquet("shops.parquet"), on="shop")
                .groupby("zone", as_index=False)["amount"].sum())
    if case == "Latest per shop":
        rows = sales("shop", "id", "amount")
        return rows.loc[rows.groupby("shop")["id"].idxmax()].sort_values("shop")
    raise ValueError(case)


def worker(engine, case, folder):
    os.chdir(folder)
    sys.path.insert(0, str(ROOT / "python"))
    import pyarrow as pa

    pa.set_cpu_count(2)
    pa.set_io_thread_count(2)
    if engine == "polars":
        import polars as pl
        pl.DataFrame({"i": [1]}).lazy().select("i").collect(engine="streaming").to_arrow()
        def execute():
            return polars_query(pl, case).collect(engine="streaming").to_arrow()
        engine_version = pl.__version__
    elif engine == "pandas":
        import io
        import pandas as pd
        # pandas loads its Parquet reader only when it is first asked for a file.
        tiny = io.BytesIO()
        pd.DataFrame({"i": [1]}).to_parquet(tiny)
        pa.Table.from_pandas(pd.read_parquet(tiny, filters=[("i", ">=", 0)]))
        def execute():
            return pa.Table.from_pandas(pandas_query(pd, case), preserve_index=False)
        engine_version = pd.__version__
    else:
        import importlib
        module = importlib.import_module(engine)
        if engine == "duckdb" and module.connect.__module__ != "_duckdb":
            raise RuntimeError("Disable the DuckDB import shim")
        db = module.connect(config={"threads": 2, "memory_limit": "512MB"})
        db.sql("SELECT 1 AS i").to_arrow_table()
        sql = SQL[case].replace("FROM sales", "FROM read_parquet('sales.parquet')").replace(
            "JOIN shops", "JOIN read_parquet('shops.parquet')")
        def execute():
            return db.sql(sql).to_arrow_table()
        engine_version = module.__version__
    cpu = time.process_time_ns()
    start = time.perf_counter_ns()
    try:
        result = execute()
    except Exception as error:
        # An engine that keeps to a limit may refuse, which is a result like any other.
        if isinstance(error, MemoryError) or str(error).startswith("Out of Memory Error"):
            print(json.dumps(dict(refused=str(error).splitlines()[0][:200], version=engine_version)))
            return
        raise
    wall = time.perf_counter_ns() - start
    cpu = time.process_time_ns() - cpu
    rss = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    # HUGEINT sums arrive through Arrow as Decimal. Never round a fractional answer.
    def integer(x):
        if isinstance(x, Decimal) and x == int(x):
            return int(x)
        if type(x) is not int:
            raise ValueError("Expected an exact integer")
        return x
    rows = [[integer(x) for x in row] for row in zip(*(col.to_pylist() for col in result.columns))]
    print(json.dumps(dict(wall_ns=wall, cpu_ns=cpu, peak_rss_bytes=rss * (1 if sys.platform == "darwin" else 1024),
                          spill_bytes=None, version=engine_version, rows=rows)))


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def prepare(folder, count):
    """Make the inputs, or take those an earlier call left in `folder`."""
    kept = folder / "answers.json"
    if kept.exists():
        kept = json.loads(kept.read_text())
        if kept["rows"] != count:
            sys.exit(f"{folder} holds {kept['rows']} rows; choose another --data")
        return kept["answers"]
    folder.mkdir(parents=True, exist_ok=True)
    answers = generate(folder, count)
    kept.write_text(json.dumps({"rows": count, "answers": answers}))
    return answers


def warm(folder):
    """Read the inputs once, so that each trial finds them in the file cache whatever ran before it."""
    for path in folder.glob("*.parquet"):
        with path.open("rb", buffering=0) as stream:
            while stream.read(1 << 24):
                pass


def run(out, count, runs, data, minutes):
    if data:
        return measure(out, count, runs, data.resolve(), minutes)
    with tempfile.TemporaryDirectory() as temp:
        return measure(out, count, runs, Path(temp), minutes)


def measure(out, count, runs, folder, minutes):
    import guard
    began = time.monotonic()
    out.parent.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, POLARS_MAX_THREADS="2", POLARS_ASYNC_THREAD_COUNT="2", OPENBLAS_NUM_THREADS="1")
    for key in ("PYTHONPATH", "MONODONS_LIB", "MONODONS_AS_DUCKDB"):
        env.pop(key, None)
    if sys.platform == "darwin":
        cpu = subprocess.check_output(["sysctl", "-n", "machdep.cpu.brand_string"], text=True).strip()
        ram = int(subprocess.check_output(["sysctl", "-n", "hw.memsize"]))
    else:
        cpu = next((line.split(":", 1)[1].strip() for line in Path("/proc/cpuinfo").read_text().splitlines()
                    if line.startswith("model name")), platform.machine())
        ram = os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES")
    library = ROOT / "build" / ("libmonodons.dylib" if sys.platform == "darwin" else "libmonodons.so")
    answers = prepare(folder, count)
    report = dict(started=datetime.now(timezone.utc).isoformat(), platform=platform.platform(), cpu=cpu,
                  ram_bytes=ram, python=platform.python_version(), pyarrow=version("pyarrow"), rows=count,
                  threads=2, sql_memory_limit="512MB", process_cap_gb=CAP_GB, deadline_seconds=DEADLINE, runs=runs,
                  script_sha256=digest(Path(__file__)), library_sha256=digest(library), sql=SQL,
                  inputs={p.name: digest(p) for p in sorted(folder.glob("*.parquet"))}, trials=[])
    if out.exists():
        old = json.loads(out.read_text())
        if any(old.get(k) != v for k, v in report.items() if k not in ("started", "trials")):
            sys.exit(f"{out} was measured in another way; choose a new output path")
        report = old
    plan = [(lap, case, slot, ENGINES[(lap + k + slot) % len(ENGINES)])
            for lap in range(runs) for k, case in enumerate(SQL) for slot in range(len(ENGINES))]
    for lap, case, slot, engine in plan[len(report["trials"]):]:
        if minutes and time.monotonic() - began > minutes * 60:
            print(len(report["trials"]), "of", len(plan), "trials; call again to go on")
            return 3
        trial = dict(case=case, engine=engine, run=lap + 1, position=slot + 1)
        if any(t["case"] == case and t["engine"] == engine and t["status"] == "memory" for t in report["trials"]):
            # It would take the machine's memory again, and disturb the others, to no other end.
            trial.update(status="memory", repeated=False)
        else:
            warm(folder)
            cmd = [sys.executable, "-I", str(Path(__file__).resolve()), "--worker", engine, case, str(folder)]
            why, _, _, _, output = guard.run(cmd, seconds=DEADLINE, cap=CAP_GB, env=env, check_exit=True)
            trial["status"] = why or "ok"
            if not why:
                try:
                    data = json.loads(output.splitlines()[-1])
                    rows = data.pop("rows", None)
                    trial.update(data)
                    if "refused" in data:
                        trial["status"] = "memory"
                    else:
                        trial["result_rows"] = len(rows)
                        if rows != answers[case]:
                            trial["status"] = "mismatch"
                except (IndexError, KeyError, ValueError, TypeError):
                    trial["status"] = "invalid output"
            if trial["status"] != "ok":
                print(case, engine, lap + 1, trial["status"], file=sys.stderr)
                if why:
                    print(output.decode(errors="replace")[-500:], file=sys.stderr)
        report["trials"].append(trial)
        pending = out.with_suffix(".partial")
        pending.write_text(json.dumps(report, indent=2) + "\n")
        pending.replace(out)
    bad = sum(r["status"] != "ok" for r in report["trials"])
    wrong = sum(r["status"] not in ("ok", "memory") for r in report["trials"])
    print(len(report["trials"]), "trials,", bad, "failed,", bad - wrong, "of them for want of memory")
    return int(bool(wrong))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--worker", nargs=3, help=argparse.SUPPRESS)
    parser.add_argument("--rows", type=int, default=10_000_000)
    parser.add_argument("--runs", type=int, default=8)
    parser.add_argument("--out", type=Path, default=Path("build/benchmark.json"))
    parser.add_argument("--data", type=Path, help="keep the inputs in this folder, 8 GB for a billion rows")
    parser.add_argument("--minutes", type=float, help="stop after this long; the same command goes on later")
    args = parser.parse_args()
    if args.worker:
        worker(*args.worker)
    elif not 1000 <= args.rows <= 1_000_000_000 or not 1 <= args.runs <= 30:
        parser.error("use 1000–1000000000 rows and 1–30 runs")
    else:
        sys.exit(run(args.out, args.rows, args.runs, args.data, args.minutes))
