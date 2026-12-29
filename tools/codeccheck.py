"""Every codec COPY can write, over pages of every kind: DuckDB, pyarrow, Polars and Monodons read back what went in. usage: codeccheck.py [rounds] [seed]"""
import os, random, sys, tempfile, shutil; sys.path[:0] = ["python", "tools"]; import monodons, duckdb, pyarrow as pa, pyarrow.parquet as pq, polars as pl; import guard; guard.steady()
n = int(sys.argv[1]) if len(sys.argv) > 1 else 12; R = random.Random(int(sys.argv[2]) if len(sys.argv) > 2 else 1); T = tempfile.mkdtemp(prefix="codec-"); bad = done = 0
def text(k):
    how = R.randrange(9); w = [R.randbytes(R.choice([1, 3, 40])).hex() for _ in range(9)]
    if how == 0: return lambda: ""
    if how == 1: return lambda: "a" * R.randrange(400)
    if how == 2: return lambda: R.randbytes(R.randrange(60)).hex()
    if how == 3: return lambda: " ".join(R.choices(w, k=R.randrange(9)))
    if how == 4: return lambda: w[0][:R.randrange(5)] + str(R.randrange(10**6))
    if how == 5: return lambda: ("ab" * 40 + "ö")[R.randrange(9):R.randrange(10, 80)]
    if how == 6: return lambda: R.randbytes(R.choice([1, 70000]) if R.random() < .01 else 5).hex()
    if how == 7: return lambda: None if R.random() < .4 else w[R.randrange(3)] * R.randrange(30)
    return lambda: chr(R.randrange(97, 99)) * R.choice([1, 2, 3, 4, 5, 63, 64, 65, 66, 67, 68, 69, 130])
for r in range(n):
    k = R.choice([0, 1, 2, 5, 13, 100, 3000, 40000]); t = pa.table({**{f"s{i}": pa.array([f() for _ in range(k)], pa.string()) for i in range(3) for f in [text(k)]}, "i": pa.array([R.choice([R.randrange(10), R.randrange(2**62)]) for _ in range(k)], pa.int64()), "same": pa.array([7] * k, pa.int32()),
        "up": pa.array(range(k), pa.int64()), "f": pa.array([R.random() if R.random() < .9 else None for _ in range(k)], pa.float64()), "l": pa.array([[R.randrange(3)] * R.randrange(4) for _ in range(k)], pa.list_(pa.int32())), "b": pa.array([R.random() < .5 for _ in range(k)], pa.bool_())})
    want = t.to_pylist(); c = monodons.connect(config={"threads": 2}); c.register("t", t)
    for codec, name in (("snappy", "SNAPPY"), ("gzip", "GZIP"), ("lz4", "LZ4"), ("lz4_raw", "LZ4"), ("zstd", "ZSTD"), ("uncompressed", "UNCOMPRESSED"), ("ZSTD, COMPRESSION_LEVEL 9", "ZSTD")):
        f = f"{T}/x.parquet"; c.execute(f"COPY (SELECT * FROM t) TO '{f}' (FORMAT parquet, {R.choice(['COMPRESSION', 'CODEC'])} {codec})"); done += 1; why = []
        for who, read in (("duckdb", lambda: duckdb.sql(f"SELECT * FROM '{f}'").to_arrow_table().to_pylist()), ("pyarrow", lambda: pq.read_table(f).to_pylist()), ("polars", lambda: pl.read_parquet(f).to_dicts()), ("monodons", lambda: c.execute(f"SELECT * FROM '{f}'").to_arrow_table().to_pylist())):
            try: why += [] if read() == want else [f"{who} reads other rows"]
            except Exception as e: why.append(f"{who}: {str(e)[:150]}")
        m = pq.ParquetFile(f).metadata
        if k and m.row_group(0).column(0).compression != name: why.append(f"it says {m.row_group(0).column(0).compression}")
        if why: bad += 1; print(f"DIFF round {r}, {k} rows, {codec}: {'; '.join(why)}")
        if SHOW := os.environ.get("SHOW"): print(k, codec, os.path.getsize(f))
for o in ("COMPRESSION none", "COMPRESSION lzo", "COMPRESSION_LEVEL 99", "COMPRESSION gzip, COMPRESSION_LEVEL 3"):
    say = []
    for m in (duckdb, monodons):
        try: m.connect().execute(f"COPY (SELECT 1 a) TO '{T}/y.parquet' (FORMAT parquet, {o})"); say.append("")
        except Exception as e: say.append(str(e).split("\n")[0])
    if say[0] != say[1]: bad += 1; print("DIFF", o, say)
shutil.rmtree(T); print(f"{done} files, {bad} differ"); sys.exit(bad > 0)
