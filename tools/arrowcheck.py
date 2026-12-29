"""Arrow data in every layout Arrow has (slices, chunks, views, dictionaries, runs, wide offsets, rare units), registered in DuckDB and Monodons and asked about; then what both give back
as Arrow, Polars and Python values. usage: arrowcheck.py [tables] [seed] [-v]       ONLY="3 17" runs just those tables."""
import os, random, re, sys
sys.path[:0] = ["python", "tools"]
from sweep import *
guarded("tables")
import duckdb, monodons, polars as pl, pyarrow.compute as pc; import guard; guard.steady()
NUMS = [int(a) for a in sys.argv[1:] if a.isdigit()]; MANY = NUMS[0] if NUMS else 100; SEED = NUMS[1] if len(NUMS) > 1 else 1
P = pa.types; nano = lambda R: pa.MonthDayNano([R.choice([0, 1, -1, 14, R.randint(-99999, 99999)]), R.choice([0, 1, -1, 40, R.randint(-99999, 99999)]), R.choice([0, 1000, -1000, 999, 86400 * 10**9, R.randint(-10**15, 10**15)])])
length = lambda R: R.choice([0, 1, -1, 86400, 10**6, 1500, R.randint(-10**9, 10**9)])
RARE = {"large_binary": (pa.large_binary(), lambda R: text(R).encode()), "binary_view": (pa.binary_view(), lambda R: text(R).encode()), "date64": (pa.date64(), lambda R: E.date() + dt.timedelta(R.randint(-40000, 40000))), "time32s": (pa.time32("s"), lambda R: dt.time(R.randint(0, 23), R.randint(0, 59), R.randint(0, 59))),
        "time64ns": (pa.time64("ns"), lambda R: dt.time(R.randint(0, 23), R.randint(0, 59), R.randint(0, 59), R.randint(0, 999999))), "monthdaynano": (pa.month_day_nano_interval(), nano), "ts_us_ny": (pa.timestamp("us", "America/New_York"), moment("us", 1)), "ts_ms_offset": (pa.timestamp("ms", "+05:30"), moment("ms", 1)),
        "dec32": (pa.decimal32(7, 2), dec(7, 2)), "dec64": (pa.decimal64(15, 4), dec(15, 4)), "dec256": (pa.decimal256(38, 6), dec(38, 6)), "dec256wide": (pa.decimal256(60, 6), dec(60, 6)), "dec_neg": (pa.decimal128(10, -2), dec(10, -2)), "bool8": (pa.bool8(), lambda R: R.choice([0, 1])), "json": (pa.json_(), lambda R: R.choice(['{"a": 1}', "[1, null]", '"x"', "1.50", "null"]))}
for u in ("s", "ms", "us", "ns"): RARE[f"dur_{u}"] = (pa.duration(u), length)
def views(t):
    """The same type with views and wide offsets inside."""
    if P.is_list(t) or P.is_large_list(t): return random.choice([pa.list_view, pa.large_list_view, pa.large_list, pa.list_])(t.value_type)
    if P.is_string(t) or P.is_large_string(t): return random.choice([pa.string_view(), pa.large_string(), pa.string()])
    return t
def cut(R, a):
    """The same values as pieces of larger arrays, in chunks that begin anywhere."""
    if len(a) == 0: return pa.chunked_array([a] * R.choice([0, 1, 3]), a.type)
    out = []; i = 0; big = R.choice([1, 3, 8, 64, 1000, 10**6])
    while i < len(a):
        n = min(len(a) - i, R.randint(1, big)) if len(out) < 40 else len(a) - i; x = a.slice(i, n); how = R.random()
        if how < 0.3:  # other values around it
            try: x = pa.concat_arrays([a.slice(0, R.choice([1, 3, 8, 13])), x, a.slice(0, 2)]); k = min(R.choice([1, 3, 8, 13]), 10**9); y = a.slice(0, k); x = pa.concat_arrays([y, a.slice(i, n), a.slice(0, 2)]).slice(len(y), n)
            except (pa.ArrowNotImplementedError, pa.ArrowInvalid): x = a.slice(i, n)
        elif how < 0.4: x = a.take(pa.array(range(i, i + n))) if not P.is_run_end_encoded(a.type) else x
        out.append(x); i += n
        if R.random() < 0.1: out.append(a.slice(0, 0))
    return pa.chunked_array(out, a.type)
def turn(R, a):
    """Another layout for the same values."""
    t = a.type; k = R.random()
    try:
        if k < 0.12 and not P.is_nested(t): return pc.run_end_encode(a, run_end_type=R.choice([pa.int16(), pa.int32(), pa.int64()]))
        if k < 0.3 and not P.is_nested(t) and not P.is_dictionary(t) and not P.is_null(t):
            d = a.dictionary_encode(null_encoding=R.choice(["mask", "encode"])); return d.cast(pa.dictionary(R.choice([pa.int8(), pa.uint8(), pa.int16(), pa.uint16(), pa.int32(), pa.uint32(), pa.int64(), pa.uint64()]), t, R.random() < 0.2))
        if k < 0.6: return a.cast(views(t))
    except (pa.ArrowNotImplementedError, pa.ArrowInvalid, pa.ArrowTypeError, pa.ArrowKeyError): pass
    return a
def layouts(R, t):
    """The table with its columns in other layouts, and up to two rare types more."""
    cols = {"id": t["id"].combine_chunks() if t.num_rows else pa.array([], pa.int32())}
    for n in t.column_names[1:]: a = t[n]; a = a.combine_chunks() if t.num_rows else pa.array([], a.type); cols[n] = turn(R, a.chunk(0) if isinstance(a, pa.ChunkedArray) else a)
    for i in range(R.choice([0, 1, 2])):
        k = R.choice(list(RARE)); ty, make = RARE[k]
        if R.random() < 0.25: ty, make = R.choice([(pa.list_(ty), lambda R, m=make: [m(R) for _ in range(R.randint(0, 3))]), (pa.struct([("a", ty), ("b", pa.int8())]), lambda R, m=make: {"a": m(R), "b": 1})])
        try: a = pa.array(column(R, t.num_rows, ty, make), ty)
        except (pa.ArrowException, OverflowError, TypeError, ValueError): kinds["not made"] += 1; continue
        cols[f"r{i}_{k}"] = turn(R, a) if R.random() < 0.5 else a
    whole = R.random() < 0.3; cs = {}
    for n, a in cols.items():
        try: cs[n] = pa.chunked_array([a], a.type) if whole else cut(R, a)
        except (pa.ArrowNotImplementedError, pa.ArrowInvalid): cs[n] = pa.chunked_array([a], a.type)
    return pa.table(cs)
def give(R, t):
    """What is registered: how it was made, and a function that makes it, since a reader is good for one query."""
    k = R.random()
    if k < 0.6: return "table", lambda: t
    if k < 0.75: bs = t.to_batches(max_chunksize=R.choice([1, 100, 5000]) if t.num_rows < 1500 else 5000); return "reader", lambda: pa.RecordBatchReader.from_batches(t.schema, iter(bs))
    try: p = pl.from_arrow(t)
    except BaseException: return "table", lambda: t
    return ("frame", lambda: p) if k < 0.9 else ("lazy frame", lambda: p.lazy())
def shape(t): return [f"{f.name}: {f.type} {f.nullable}" for f in t.schema]
def outcome(f):
    try: r = f(); return r
    except pl.exceptions.PanicException as e: return f"Panic {e}"
    except Exception as e: return f"{type(e).__name__} {str(e).splitlines()[0][:200] if str(e) else ''}"
def differ(kind, about, k, how, x, y):
    if type(x) is type(y) and not isinstance(x, (pa.Table, pl.DataFrame)) and x == y: return
    if isinstance(x, str) and isinstance(y, str) and x.split()[0] == y.split()[0]: return
    if isinstance(x, str) and isinstance(y, str): kinds["another error"] += 1; return
    if isinstance(x, str): say(f"ONLY MONODONS {kind}", re.sub(r"\d+", "#", x)[:90], about[:60], f"table {k}", how, x[:200]); return
    if isinstance(y, str): say("FAULT" if "Internal" in y or "Fatal" in y else f"refused {kind}", re.sub(r"\d+|'.*?'|\".*?\"", "#", y)[:90], about[:60], f"table {k}", how, y[:200]); return
    i = next((i for i, (p, q) in enumerate(zip(x, y)) if p != q), min(len(x), len(y))); say(f"WRONG {kind}", re.sub(r"\d+", "#", about)[:50], f"table {k}", how, f"{len(x)}/{len(y)} at {i} | d", str(x[i:i + 1])[:250], "| b", str(y[i:i + 1])[:250])
only = [int(x) for x in os.environ.get("ONLY", "").split()] or range(int(os.environ.get("FROM", "0")), MANY)
for k in only:
    R = random.Random(f"arrow {SEED} {k}"); random.seed(k); t = layouts(R, table(R)); how, make = give(R, t); print(f"@{k} {how} {t.num_rows} rows {[str(f.type) for f in t.schema]}"[:400], flush=True); kinds["tables"] += 1
    try: t.validate(full=True)
    except pa.ArrowInvalid: kinds["pyarrow made it invalid"] += 1; continue
    d, b = duckdb.connect(), monodons.connect(config={"threads": R.choice([1, 2, 4])}); [c.execute("SET TimeZone='UTC'") for c in (d, b)]
    # A column DuckDB cannot take leaves the rest.
    keep = []
    for n in t.column_names:
        x, y = [outcome(lambda: [c.register("x", t.select(["id", n]) if n != "id" else t.select([n])), value(c.execute(f"SELECT {quote(n)} FROM x").fetchall()), str(c.description[0][1])][1:]) for c in (d, b)]; kinds["columns"] += 1
        about = str(t.schema.field(n).type)
        if isinstance(x, str) or isinstance(y, str): differ("column", about, k, "", x, y); continue
        if x != y: say("WRONG column", about[:70], f"table {k}", n, "| d", x[1], next((f"{i}: {p[:150]} | b {q[:150]}" for i, (p, q) in enumerate(zip(x[0].split("), ("), y[0].split("), ("))) if p != q), ""), y[1]); continue
        keep.append(n)
    if "id" not in keep: continue
    t = t.select(keep); how, make = give(R, t); [c.unregister("x") for c in (d, b)]
    x, y = [outcome(lambda: (c.register("F", make()), c.execute("CREATE TABLE truth AS SELECT * FROM F"))[:0]) for c in (d, b)]
    if isinstance(x, str) or isinstance(y, str): differ("table", str(how), k, how, x, y); continue
    cols = [c for c in d.execute("DESCRIBE truth").fetchall() if c[0] != "id"]; qs = list(questions(R, [c[0] for c in cols], [c[1] for c in cols], d)); R.shuffle(qs)
    for q in qs[:40]:
        q = q if how == "table" else q.replace("FROM F", "FROM truth"); x, y = run(d, q), run(b, q); kinds["asked"] += 1
        if isinstance(x, tuple) and isinstance(y, tuple): differ("types", q, k, how, x[0], y[0]); x, y = x[1], y[1]
        if "unnest(" in q and isinstance(x, list) and isinstance(y, list): x.sort(); y.sort()  # rows of one id come in any order
        if "GROUP BY" in q and isinstance(x, list) and isinstance(y, list): x, y = [[r.replace("[-0.0,", "[0.0,") for r in z] for z in (x, y)]  # either zero may name their group
        differ("rows", q, k, q[:200], x, y)
    # What comes out.
    for q in ["SELECT * FROM truth ORDER BY id"] + [q for q in qs if "GROUP BY" in q or "min(" in q or "unnest" in q][:6]:
        q = q.replace("FROM F", "FROM truth"); size = R.choice([1, 7, 1000, 10**6]) if t.num_rows < 1500 else 10**5; kinds["given back"] += 1
        x, y = [outcome(lambda: c.execute(q).to_arrow_table()) for c in (d, b)]
        if isinstance(x, str) or isinstance(y, str): differ("as Arrow", q, k, q[:150], x, y); continue
        if shape(x) != shape(y): differ("Arrow types", q, k, q[:150], shape(x), shape(y)); continue
        z = outcome(lambda: y.validate(full=True))
        if z is not None: say("INVALID", z[:80], f"table {k}", q[:150]); continue
        for n in range(x.num_columns) if "unnest(" not in q else []:
            p, r = [outcome(lambda: [value(v) for v in m.column(n).to_pylist()]) for m in (x, y)]; differ("Arrow values", str(x.schema[n].type), k, q[:150], p, r)
        r = outcome(lambda: b.execute(q).to_arrow_reader(size).read_all())
        if isinstance(r, str) or shape(r) != shape(y) or value(r.to_pylist()) != value(y.to_pylist()): say("WRONG reader", "", f"table {k}", q[:150], str(r)[:200])
        x, y = [outcome(lambda: c.sql(q).pl()) for c in (d, b)]
        if isinstance(x, str) or isinstance(y, str): differ("as Polars", q, k, q[:150], x, y); continue
        differ("Polars types", q, k, q[:150], [re.sub(r"Array\(([^()]*(?:\([^()]*(?:\([^()]*(?:\([^()]*\))*[^()]*\))*[^()]*\))*[^()]*), shape=\(\d+,\)\)", r"List(\1)", str(v)) for v in x.schema.items()] if "Array" not in str(x.schema) else [], [str(v) for v in y.schema.items()] if "Array" not in str(x.schema) else [])
        for n in x.columns if x.columns == y.columns and "unnest(" not in q else []: differ("Polars values", str(x[n].dtype), k, q[:150], *[outcome(lambda: [value(v) for v in m[n].to_list()]) for m in (x, y)])
        # And back in again.
        p, r = [outcome(lambda: (c.register("back", c.execute(q).to_arrow_table()), run(c, "SELECT * FROM back"))[1]) for c in (d, b)]
        if "unnest(" not in q: differ("back", q, k, q[:150], p if isinstance(p, str) else p[0] + p[1], r if isinstance(r, str) else r[0] + r[1])
    # Rows taken in turns: some as values, the rest as Arrow, some more.
    for _ in range(3):
        q = R.choice(["SELECT * FROM truth ORDER BY id", "SELECT id FROM truth ORDER BY id", "SELECT range FROM range(7000)", "DESCRIBE (SELECT 1 a, 2 b)", "SELECT 1 WHERE false", "INSERT INTO truth (id) SELECT -1 RETURNING id", "CREATE OR REPLACE TABLE z AS SELECT 1 a"]); steps = [R.choice([("one",), ("many", 1), ("many", 0), ("many", 3), ("many", 2047), ("many", 2048), ("many", 2049), ("many", 5000), ("all",), ("arrow",), ("reader",)]) for _ in range(R.randint(2, 7))]
        def take(c):
            c.execute(q); out = []
            for what, *n in steps:
                x = outcome({"one": c.fetchone, "many": lambda: c.fetchmany(*n), "all": c.fetchall, "arrow": c.to_arrow_table, "reader": lambda: c.to_arrow_reader(100)}[what])
                if what in ("arrow", "reader"): x = x if isinstance(x, str) else [] if x is None else (x if what == "arrow" else x.read_all()).column(0).to_pylist()  # None when there is nothing left
                out.append(x if isinstance(x, str) else value(x))
            return out
        kinds["taken in turns"] += 1; x, y = outcome(lambda: take(d)), outcome(lambda: take(b)); differ("turns", q, k, str(steps), x, y)
    d.close(); b.close()
print(f"{kinds['tables']} tables, {dict(kinds)}")
