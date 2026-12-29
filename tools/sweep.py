"""What the sweeps over random tables share: running in guarded children that go on after a crash, tables of every type, queries over them, and counting what differs."""
import collections, datetime as dt, decimal, os, random, re, sys, uuid
sys.path[:0] = ["python", "tools"]
import guard
def guarded(what):
    """Runs this program again in a guarded child, from the case after the one it died at. Every case prints `@number about`, the end `number what,`. Ends with 1 when it died or says FAULT or WRONG."""
    if "PQ_CHILD" in os.environ: return
    guard.ready(); at = 0; text = ""
    while True:
        why, wall, _, peak, out = guard.run([sys.executable, *sys.argv], seconds=3000, env=dict(os.environ, PQ_CHILD="1", FROM=str(at))); out = out.decode("utf8", "replace")
        seen = re.findall(r"^@(\d+) (.*)$", out, re.M); text += re.sub(r"^@.*\n", "", out, flags=re.M)
        if re.search(rf"^\d+ {what},", out, re.M) or not seen: break
        at = int(seen[-1][0]) + 1; text += f"DIED at {seen[-1][1][:300]} {why or ''} {peak:.0f} MB\n"
        if text.count("DIED") > 25: break
    # The last line is of the rounds after the last crash alone, and whoever reads only that is to hear of the others.
    if died := len(re.findall(r"^DIED at ", text, re.M)):
        head, _, last = text.rstrip().rpartition("\n"); text = head + "\n" + re.sub(r"\b(\d+) (differ|bad)\b", lambda m: f"{int(m[1]) + died} {m[2]}", last) + f", {died} DIED"
    print(text); sys.exit(1 if died or re.search(r"^(FAULT|WRONG)\b", text, re.M) else 0)
import pyarrow as pa
D = decimal.Decimal; UTC = dt.timezone.utc; E = dt.datetime(1970, 1, 1)
nan, inf = float("nan"), float("inf")
WORDS = ["", "a", "b", "abc", "abcd", "prefix_shared_one", "prefix_shared_two", "é", "日本語", "😀", "\x00", "a\x00b", "z" * 40, "\U0010ffff", "Z", " "]
def ints(lo, hi): return lambda R: R.choice([0, 1, lo, hi, lo + 1, hi - 1, R.randint(lo, hi), R.randint(max(lo, -50), min(hi, 50))])
floats = lambda R: R.choice([0.0, -0.0, 1.5, -1.5, nan, inf, -inf, 1e300, 5e-324, R.gauss(0, 100), float(R.randint(-9, 9))])
small = lambda R: R.choice([0.0, -0.0, 1.5, -1.5, nan, inf, -inf, float(R.randint(-9, 9))])
text = lambda R: R.choice(WORDS) if R.random() < 0.7 else "".join(R.choice("abcxyz é") for _ in range(R.randint(0, 20)))
def moment(unit, tz=None): return lambda R: (E.replace(tzinfo=UTC) if tz else E) + dt.timedelta(days=R.choice([0, 1, -1, 19000, -30000, R.randint(-60000, 60000)]), **{"seconds": R.choice([0, R.randint(0, 86399)])}, **({} if unit == "s" else {"milliseconds": R.choice([0, 1, 999])}), **({"microseconds": R.choice([0, 1, 999])} if unit in ("us", "ns") else {}))
def dec(p, s): return lambda R: D(R.choice([0, 1, -1, 10**p - 1, 1 - 10**p, R.randint(1 - 10**p, 10**p - 1), R.randint(-99, 99)])).scaleb(-s, decimal.Context(prec=80))
FLAT = {"bool": (pa.bool_(), lambda R: R.random() < 0.5), "null": (pa.null(), lambda R: None), "string": (pa.string(), text), "large_string": (pa.large_string(), text), "string_view": (pa.string_view(), text), "binary": (pa.binary(), lambda R: text(R).encode() + R.choice([b"", b"\xff", b"\x00\x80"])), "fixed3": (pa.binary(3), lambda R: bytes(R.randrange(256) for _ in range(3))),
        "uuid": (pa.uuid(), lambda R: uuid.UUID(int=R.choice([0, 1, 2**128 - 1, 2**127, R.getrandbits(128)])).bytes), "dict": (pa.dictionary(pa.int32(), pa.string()), text), "float": (pa.float32(), small), "double": (pa.float64(), floats), "half": (pa.float16(), small), "date32": (pa.date32(), lambda R: E.date() + dt.timedelta(days=R.randint(-99999, 99999))), "date64": (pa.date64(), lambda R: E.date() + dt.timedelta(days=R.randint(-99999, 99999))),
        "time32ms": (pa.time32("ms"), lambda R: dt.time(R.randint(0, 23), R.randint(0, 59), R.randint(0, 59), R.choice([0, 999000]))), "time64us": (pa.time64("us"), lambda R: dt.time(R.randint(0, 23), R.randint(0, 59), R.randint(0, 59), R.randint(0, 999999)))}
for b in (8, 16, 32, 64): FLAT[f"int{b}"] = (getattr(pa, f"int{b}")(), ints(-2**(b - 1), 2**(b - 1) - 1)); FLAT[f"uint{b}"] = (getattr(pa, f"uint{b}")(), ints(0, 2**b - 1))
for u in ("s", "ms", "us", "ns"): FLAT[f"ts_{u}"] = (pa.timestamp(u), moment(u)); FLAT[f"tstz_{u}"] = (pa.timestamp(u, "UTC"), moment(u, 1))
for p, s in ((4, 2), (9, 0), (9, 9), (18, 3), (19, 4), (38, 10), (38, 38)): FLAT[f"dec{p}_{s}"] = (pa.decimal128(p, s), dec(p, s))
def nested(R, depth=0):
    """A type made of others, and what makes a value of it."""
    k = R.choice(["flat"] * (1 + 2 * depth) + ["list", "struct", "map", "large_list", "fixed_list"])
    if k == "flat": n = R.choice([x for x in FLAT if x not in ("null", "half", "dict", "string_view", "fixed3")]); return FLAT[n]
    if k == "struct":
        fs = [(f"f{i}" if R.random() < 0.8 else R.choice(["F 1", "é", "a.b"]) + str(i), nested(R, depth + 1)) for i in range(R.randint(1, 3))]
        return pa.struct([pa.field(n, t[0], nullable=True) for n, t in fs]), lambda R: {n: t[1](R) if R.random() < 0.85 else None for n, t in fs}
    ty, make = nested(R, depth + 1)
    if k == "map": key = FLAT[R.choice(["string", "int32", "date32"])]; return pa.map_(key[0], ty), lambda R: list({repr(q): (q, make(R) if R.random() < 0.85 else None) for q in (key[1](R) for _ in range(R.choice([0, 1, 2, 5])))}.values())
    if k == "fixed_list": return pa.list_(ty, 2), lambda R: [make(R), make(R) if R.random() < 0.8 else None]
    return (pa.list_ if k == "list" else pa.large_list)(ty), lambda R: [make(R) if R.random() < 0.85 else None for _ in range(R.choice([0, 0, 1, 2, 3, 9]))]
def column(R, n, ty, make):
    how = R.choice(["any", "few", "runs", "sorted", "none", "one", "late nulls", "no nulls"]); holes = {"no nulls": 0, "one": 0, "none": 1}.get(how, R.choice([0, 0.02, 0.3, 0.9]))
    if how == "few": pool = [make(R) for _ in range(R.choice([1, 2, 5, 30]))]; xs = [R.choice(pool) for _ in range(n)]
    elif how == "one": x = make(R); xs = [x] * n
    elif how == "runs":
        xs = []
        while len(xs) < n: xs += [make(R)] * R.choice([1, 7, 8, 9, 63, 64, 65, 500])
        xs = xs[:n]
    else: xs = [make(R) for _ in range(n)]
    if how == "sorted":
        try: xs = sorted(xs, key=lambda x: (x is None, x != x, x if x is not None else 0))
        except TypeError: pass
    if how == "late nulls": return [x if i < n * 0.6 else None for i, x in enumerate(xs)]
    return [None if R.random() < holes else x for x in xs]
def table(R, wide=6):
    n = R.choice([0, 1, 2, 7, 8, 9, 100, 1000, 1025, 2048, 5000]); cols = [("id", pa.array(range(n), pa.int32()))]
    for i in range(R.randint(1, wide)):
        kind = R.choice(list(FLAT) + ["nested"] * 14); ty, make = nested(R) if kind == "nested" else FLAT[kind]
        if kind == "nested": n0 = min(n, 1025)
        xs = column(R, n, ty, make)
        try: a = pa.array(xs, ty.value_type if pa.types.is_dictionary(ty) else ty)
        except (pa.ArrowInvalid, pa.ArrowNotImplementedError, OverflowError) as e: continue
        cols.append((f"c{i}_{kind.split('_')[0]}" if R.random() < 0.9 else R.choice(["Weird Name", "é", "a.b", "SELECT"]) + str(i), a.dictionary_encode() if pa.types.is_dictionary(ty) else a))
    return pa.table([c for _, c in cols], names=[k for k, _ in cols])
def value(v):
    if isinstance(v, float): return "nan" if v != v else repr(v)
    if isinstance(v, (list, tuple)): return "[" + ", ".join(map(value, v)) + "]"
    if isinstance(v, dict): return "{" + ", ".join(f"{value(k)}: {value(x)}" for k, x in v.items()) + "}"
    return repr(v)
def run(c, q):
    try: r = c.execute(q); return [str(d[1]) for d in r.description], [value(x) for x in r.fetchall()]
    except Exception as e: return f"{type(e).__name__} {str(e).splitlines()[0][:200]}"
quote = lambda s: '"' + s.replace('"', '""') + '"'
def questions(R, names, types, con):
    """Queries over `F`; most of them look at one column."""
    yield "SELECT * FROM F ORDER BY id"; yield "SELECT count(*) FROM F"; yield "SELECT max(id), min(id), sum(id) FROM F"
    for c, ty in zip(names, types):
        q = quote(c); deep = ty.endswith("]") or ty.startswith(("STRUCT", "MAP"))
        yield f"SELECT count({q}), count(*) - count({q}) FROM F"; yield f"SELECT id FROM F WHERE {q} IS NULL ORDER BY id"; yield f"SELECT id, {q} FROM F WHERE {q} IS NOT NULL ORDER BY id LIMIT 20 OFFSET {R.choice([0, 3, 900])}"
        got = con.execute(f"SELECT DISTINCT ({q})::VARCHAR FROM truth WHERE {q} IS NOT NULL ORDER BY 1 LIMIT 200").fetchall(); vs = [x[0] for x in got if "\0" not in x[0]]
        lit = lambda: "'" + R.choice(vs).replace("'", "''") + f"'::{ty}"
        if deep:
            if ty.startswith("STRUCT") and ty.endswith(")"):
                for f in con.execute(f"SELECT DISTINCT unnest(struct_keys({q})) FROM truth").fetchall(): yield f"SELECT id, {q}.{quote(f[0])} FROM F ORDER BY id"; yield f"SELECT count({q}.{quote(f[0])}) FROM F WHERE {q}.{quote(f[0])} IS NOT NULL"
            elif ty.endswith("]"): yield f"SELECT id, len({q}) FROM F ORDER BY id"; yield f"SELECT id, unnest({q}) FROM F ORDER BY id"; yield f"SELECT id FROM F WHERE len({q}) > 1 ORDER BY id"
            else: yield f"SELECT id, map_keys({q}), cardinality({q}) FROM F ORDER BY id"
            continue
        if ty == '"NULL"': continue
        yield f"SELECT min({q}), max({q}), count(DISTINCT {q}) FROM F"; yield f"SELECT {q}, count(*), min(id) FROM F GROUP BY {q} ORDER BY 3"
        if ty not in ("BLOB", "NULL"): yield f"SELECT id FROM F ORDER BY {q} {R.choice(['', 'DESC', 'NULLS FIRST'])}, id LIMIT 7"
        if not vs: continue
        for op in ("=", "<>", "<", "<=", ">", ">="): yield f"SELECT id FROM F WHERE {q} {op} {lit()} ORDER BY id"
        yield f"SELECT count(*) FROM F WHERE {q} IN ({lit()}, {lit()}, {lit()})"; yield f"SELECT id FROM F WHERE {q} BETWEEN {lit()} AND {lit()} ORDER BY id"; yield f"SELECT id FROM F WHERE {q} = {lit()} OR id < 3 ORDER BY id"; yield f"SELECT id FROM F WHERE NOT ({q} >= {lit()}) AND id % 2 = 0 ORDER BY id"
        yield f"SELECT id FROM F WHERE {q} IS DISTINCT FROM {lit()} ORDER BY id"; yield f"SELECT count(*) FROM F WHERE {q} IN (SELECT {q} FROM F WHERE id < 5)"
        if ty == "VARCHAR":
            p = R.choice(vs)[:R.randint(0, 3)].replace("'", "''").replace("%", "").replace("_", "")
            for k in (f"LIKE '{p}%'", f"NOT LIKE '{p}%'", f"LIKE '%{p}'", f"ILIKE '%{p}%'", "= ''"): yield f"SELECT id FROM F WHERE {q} {k} ORDER BY id"
        if ty in ("FLOAT", "DOUBLE"): yield f"SELECT id FROM F WHERE {q} = 'nan'::{ty} ORDER BY id"; yield f"SELECT id FROM F WHERE {q} > 0 ORDER BY id"; yield f"SELECT id FROM F WHERE isnan({q}) ORDER BY id"; yield f"SELECT id FROM F WHERE {q} = 0 ORDER BY id"; yield f"SELECT id FROM F WHERE {q} <> 0 ORDER BY id"
NUMBER = re.compile(r"U?(TINYINT|SMALLINT|INTEGER|BIGINT|HUGEINT)|DECIMAL.*")
def close(x, y, slack):
    """Whether two answers are one but for what a DOUBLE cannot hold."""
    number = lambda v: isinstance(v, (int, float, D)) and not isinstance(v, bool)
    if type(x) is int and type(y) is int: return x == y
    if number(x) and number(y): x, y = float(x), float(y); return x == y or x != x and y != y or abs(x - y) <= max(1e-9 * max(abs(x), abs(y)), slack)
    if isinstance(x, (list, tuple)): return isinstance(y, (list, tuple)) and len(x) == len(y) and all(close(p, q, slack) for p, q in zip(x, y))
    if isinstance(x, dict): return isinstance(y, dict) and close(list(x.items()), list(y.items()), slack)
    return type(x) is type(y) and x == y
def gone_over(error, duck, blood, q, *given):
    """What to call it where DuckDB alone fails, because a number went over the end of its type: `` where that is not why. DuckDB adds up in another order and may fail on the way to a total that fits, so an error of its own
    says nothing about our answer, which could have wrapped. It is asked again with the tables' numbers as DOUBLE, where nothing goes over: `DuckDB overflows` where that is near ours, `OVERFLOW` where it is not or does not
    say, and then somebody has to look. What wrapped is off by a power of two, far more than a DOUBLE rounds. Counters like i, id and g stay as they are."""
    if "verflow in " not in str(error): return ""
    try:
        slack = 0; duck.execute("CREATE SCHEMA IF NOT EXISTS soft")
        for t, names, types in duck.execute("SELECT table_name, list(column_name ORDER BY column_index), list(data_type ORDER BY column_index) FROM duckdb_columns() WHERE schema_name = 'main' AND NOT internal GROUP BY table_name").fetchall():
            ns = [f'"{n}"' for n, y in zip(names, types) if NUMBER.fullmatch(y) and n not in ("i", "id", "g")]
            duck.execute(f'CREATE OR REPLACE TABLE soft."{t}" AS SELECT *' + (f" REPLACE ({', '.join(f'{n}::DOUBLE AS {n}' for n in ns)})" if ns else "") + f' FROM main."{t}"')
            if ns: m = duck.execute(f"SELECT count(*) * greatest({', '.join(f'max(abs({n}))' for n in ns)}, 0) FROM soft.\"{t}\"").fetchone()[0]; slack = max(slack, 1e-12 * (m or 0))
        duck.execute("SET search_path = 'soft,main'"); return "DuckDB overflows" if close(duck.execute(q, *given).fetchall(), blood.execute(q, *given).fetchall(), slack) else "OVERFLOW"
    except Exception: return "OVERFLOW"
    finally: duck.execute("RESET search_path"); duck.execute("DROP SCHEMA IF EXISTS soft CASCADE")
kinds = collections.Counter(); shown = []; seen = collections.Counter(); most = 100 if "-v" in sys.argv else 2
def say(kind, about, *what):
    kinds[kind] += 1; seen[kind, about] += 1
    if seen[kind, about] <= most: print(kind, about, "|", *what, flush=True)
