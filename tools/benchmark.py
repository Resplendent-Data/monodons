"""Reproduce the Monodons preview's synthetic Parquet benchmarks, keeping every trial."""
import argparse
from collections import Counter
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
ENGINES = ["monodons", "duckdb", "polars"]
SQL = {
    "Filtered sum": "SELECT sum(amount) AS total FROM sales WHERE amount >= 950",
    "Group totals": "SELECT shop, sum(amount) AS total FROM sales GROUP BY shop ORDER BY shop",
    "Distinct buyers": "SELECT count(DISTINCT buyer) AS buyers FROM sales",
    "Top 50": "SELECT id, amount FROM sales ORDER BY amount DESC, id LIMIT 50",
    "Join and group": "SELECT zone, sum(amount) AS total FROM sales JOIN shops USING (shop) GROUP BY zone ORDER BY zone",
    "Latest per shop": "SELECT shop, id, amount FROM sales QUALIFY row_number() OVER (PARTITION BY shop ORDER BY id DESC) = 1 ORDER BY shop",
}


def generate(folder, n):
    import pyarrow as pa
    import pyarrow.compute as pc
    import pyarrow.parquet as pq

    # Fixed integer arithmetic in 1M-row chunks keeps the inputs and exact reference results portable up to 100M rows.
    chunk = 65536 * 16
    schema = pa.schema([("id", pa.int64()), ("shop", pa.int64()), ("amount", pa.int64()), ("buyer", pa.int64())])
    totals, buyers_seen, latest = Counter(), set(), {}
    filtered_sum = 0
    top = []
    c_mul = pa.scalar(2654435761, pa.int64())
    c_add = pa.scalar(1013904223, pa.int64())
    c_mask = pa.scalar(0xffffffff, pa.int64())
    c_255 = pa.scalar(255, pa.int64())
    c_1000 = pa.scalar(1000, pa.int64())
    c_50021 = pa.scalar(50021, pa.int64())
    c_950 = pa.scalar(950, pa.int64())
    shops_table = pa.table({"shop": pa.array(range(256), pa.int64()), "zone": pa.array([i % 8 for i in range(256)], pa.int64())})
    pq.write_table(shops_table, folder / "shops.parquet", row_group_size=65536, compression="zstd")
    with pq.ParquetWriter(folder / "sales.parquet", schema, compression="zstd") as writer:
        for start in range(0, n, chunk):
            end = min(start + chunk, n)
            ids = pa.array(range(start, end), pa.int64())
            rand = pc.bit_wise_and(pc.add(pc.multiply(ids, c_mul), c_add), c_mask)
            shop = pc.bit_wise_and(pc.shift_right(rand, 16), c_255)
            r3 = pc.shift_right(rand, 3)
            amount = pc.subtract(r3, pc.multiply(pc.divide(r3, c_1000), c_1000))
            buyer = pc.subtract(rand, pc.multiply(pc.divide(rand, c_50021), c_50021))
            batch = pa.table({"id": ids, "shop": shop, "amount": amount, "buyer": buyer})
            writer.write_table(batch, row_group_size=65536)
            filtered_sum += pc.sum(pc.filter(amount, pc.greater_equal(amount, c_950))).as_py() or 0
            agg = batch.group_by("shop").aggregate([("amount", "sum"), ("id", "max")])
            for s, tot, mx in zip(agg["shop"].to_pylist(), agg["amount_sum"].to_pylist(), agg["id_max"].to_pylist()):
                totals[s] += tot
                latest[s] = (mx, amount[mx - start].as_py())
            if len(buyers_seen) < 50021:
                buyers_seen.update(pc.unique(buyer).to_pylist())
            if len(top) < 50 or top[-1][2] < 999:
                cutoff = top[-1][2] if len(top) == 50 else 0
                mask = pc.greater_equal(amount, pa.scalar(cutoff, pa.int64()))
                top.extend((-a, i, a) for i, a in zip(pc.filter(ids, mask).to_pylist(), pc.filter(amount, mask).to_pylist()))
                top.sort()
                del top[50:]
    zones = Counter()
    for s, tot in totals.items():
        zones[s % 8] += tot
    return {
        "Filtered sum": [[filtered_sum]],
        "Group totals": [[k, totals[k]] for k in sorted(totals)],
        "Distinct buyers": [[len(buyers_seen)]],
        "Top 50": [[i, a] for _, i, a in top],
        "Join and group": [[k, zones[k]] for k in sorted(zones)],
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
        return sales.filter(pl.col("id") == pl.col("id").max().over("shop")).select("shop", "id", "amount").sort("shop")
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
    result = execute()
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


def run(out, count, runs):
    import guard
    if out.exists():
        sys.exit(f"Choose a new output path; {out} already exists")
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
    report = dict(started=datetime.now(timezone.utc).isoformat(), platform=platform.platform(), cpu=cpu,
                  ram_bytes=ram, python=platform.python_version(), pyarrow=version("pyarrow"), rows=count,
                  threads=2, sql_memory_limit="512MB", polars_memory_limit=None, runs=runs,
                  script_sha256=digest(Path(__file__)), library_sha256=digest(library), sql=SQL, trials=[])
    with tempfile.TemporaryDirectory() as temp:
        folder = Path(temp)
        answers = generate(folder, count)
        report["inputs"] = {p.name: digest(p) for p in sorted(folder.glob("*.parquet"))}
        for lap in range(runs):
            for k, case in enumerate(SQL):
                for slot in range(len(ENGINES)):
                    engine = ENGINES[(lap + k + slot) % len(ENGINES)]
                    cmd = [sys.executable, "-I", str(Path(__file__).resolve()), "--worker", engine, case, temp]
                    why, _, _, _, output = guard.run(cmd, seconds=60, cap=8, env=env, check_exit=True)
                    trial = dict(case=case, engine=engine, run=lap + 1, position=slot + 1, status=why or "ok")
                    if not why:
                        try:
                            data = json.loads(output.splitlines()[-1])
                            rows = data.pop("rows")
                            trial.update(data, result_rows=len(rows))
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
    print(len(report["trials"]), "trials,", bad, "failed")
    return int(bool(bad))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--worker", nargs=3, help=argparse.SUPPRESS)
    parser.add_argument("--rows", type=int, default=10000000)
    parser.add_argument("--runs", type=int, default=6)
    parser.add_argument("--out", type=Path, default=Path("build/benchmark.json"))
    args = parser.parse_args()
    if args.worker:
        worker(*args.worker)
    elif not 1000 <= args.rows <= 100000000 or not 1 <= args.runs <= 30:
        parser.error("use 1000–100000000 rows and 1–30 runs")
    else:
        sys.exit(run(args.out, args.rows, args.runs))
