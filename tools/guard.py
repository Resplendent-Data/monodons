"""Keeps test runs from taking the machine down: every engine process gets a memory cap, a time limit and its own process group."""
import atexit, contextlib, ctypes, hashlib, os, re, shutil, signal, subprocess, sys, tempfile, threading, time
MAC = sys.platform == "darwin"
LIB = ctypes.CDLL("/usr/lib/libproc.dylib", use_errno=True) if MAC else None
# Keep test outputs in a single ignored directory.
tempfile.tempdir = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "build", "tmp"); os.makedirs(tempfile.tempdir, exist_ok=True)
GB = float(os.environ.get("CAP_GB", 3))
slow = 0
class TooSlow(Exception): pass
@contextlib.contextmanager
def clock(c, seconds):
    """Stops what a connection does after so many seconds, which then is `TooSlow`. An interrupt that this clock did not ask for is the engine's own mistake: it stays an InterruptException, and is told as well, as DuckDB may refuse the same query."""
    struck = []
    def strike(): struck.append(1); c.interrupt()
    late = threading.Timer(seconds, strike); late.start()
    try: yield
    except Exception as e:
        if type(e).__name__ != "InterruptException": raise
        if struck: raise TooSlow(f"stopped after {seconds:.0f} s") from None
        print("CRASH: interrupted without a clock", flush=True); raise
    finally: late.cancel(); late.join()  # so that it cannot strike what comes next
def stopped(*answers):
    """Whether a clock stopped one of these. On a full machine that says nothing of the engine, so it is no difference: the check goes on, but its last line is `N too slow`, and it is asked again by itself."""
    global slow; late = any(isinstance(x, str) and "TooSlow" in x for x in answers); slow += late; return late
@atexit.register
def said():
    if slow: print(f"{slow} too slow", flush=True)
DUCK = os.path.join(os.path.dirname(__import__("duckdb_cli").__file__), "duckdb") if __import__("importlib.util").util.find_spec("duckdb_cli") else None  # the real binary: the script in bin/ only launches it, and outlives nothing

def footprint(pid):
    """Bytes the process holds, compressed and swapped memory included; 0 once it is gone."""
    if not MAC:
        try: return sum(int(n) for n in re.findall(r"(?:RssAnon|VmSwap):\s+(\d+)", open(f"/proc/{pid}/status").read())) * 1024
        except (FileNotFoundError, ProcessLookupError): return 0
    buf = ctypes.create_string_buffer(512)
    return int.from_bytes(buf.raw[72:80], "little") if LIB.proc_pid_rusage(pid, 0, buf) == 0 else 0

last = {}  # of the process `run` measured last: its `peak` as the system counts it, the bytes it `wrote` to files, and its instructions (`ops`), which other work does not change
mine = threading.local()  # the same, for whoever runs several at once
def tell(pid):
    if not MAC: return
    buf = ctypes.create_string_buffer(512); at = lambda k: int.from_bytes(buf.raw[k:k + 8], "little")
    if LIB.proc_pid_rusage(pid, 4, buf) == 0 and at(240): mine.last = dict(peak=at(240), wrote=at(232), ops=at(248)); last.update(mine.last)

def highest(pid):
    """On Linux, the most the process has held so far; what the system says once it ended counts its parent too."""
    try: return int(re.search(r"VmHWM:\s+(\d+)", open(f"/proc/{pid}/status").read())[1]) * 1024
    except (FileNotFoundError, ProcessLookupError, TypeError): return 0

def free_share():
    """Share of memory that is neither wired, compressed nor actively used."""
    if not MAC:
        v = {k: int(n) for k, n in re.findall(r"(\w+):\s+(\d+)", open("/proc/meminfo").read())}
        return v["MemAvailable"] / v["MemTotal"]
    v = {k: int(n) for k, n in re.findall(r"([A-Za-z -]+?):\s+(\d+)\.", subprocess.run(["vm_stat"], capture_output=True, text=True).stdout)}
    total = int(subprocess.run(["sysctl", "-n", "hw.memsize"], capture_output=True, text=True).stdout) / 16384
    return (v["Pages free"] + v["Pages inactive"] + v["Pages speculative"]) / total

MADE = re.compile(r'(?:^|;)\s*CREATE\s+(?:OR\s+REPLACE\s+)?(TEMP(?:ORARY)?\s+)?TABLE\s+(?:IF\s+NOT\s+EXISTS\s+)?("[^"]+"|[\w.]+)\s+AS\b', re.I)
SEEN = re.compile(r"((?:^|;)\s*CREATE\s+(?:OR\s+REPLACE\s+)?(?:TEMP(?:ORARY)?\s+)?)VIEW(?=\s+[\w\"]+\s+AS\s+(?:SELECT \* )?FROM (?:read_parquet\(|')[^;]*$)", re.I)
def soil(c, name, temp="", plain=False):
    """Puts a value that other rows have under every NULL of a stored table, as `nullif` leaves it. What reads it all the same gives an answer that no table without them shows."""
    try:
        cols = [r[0] for r in c.execute(f"DESCRIBE {name}").fetchall()]; n = c.execute(f"SELECT count(*) FROM {name}").fetchall()[0][0]
        if not 0 < n < 1_500_000: return
        nulls = c.execute("SELECT " + ", ".join(f'count(*) - count("{x}")' for x in cols) + f" FROM {name}").fetchall()[0]; to = {}
        for x, k in zip(cols, nulls):
            if not 0 < k < n: continue
            e = f"""nullif(coalesce("{x}", (SELECT list(z) FROM (SELECT "{x}" AS z FROM {name} WHERE "{x}" IS NOT NULL LIMIT 40))[1 + rowid % least(40, {n - k})]), CASE WHEN "{x}" IS NULL THEN (SELECT list(z) FROM (SELECT "{x}" AS z FROM {name} WHERE "{x}" IS NOT NULL LIMIT 40))[1 + rowid % least(40, {n - k})] END) AS "{x}\""""
            try: bad = c.execute(f'SELECT count(*) FROM (SELECT "{x}" AS soil_was FROM {name}) soil_l POSITIONAL JOIN (SELECT {e} FROM {name}) soil_r WHERE soil_l.soil_was IS DISTINCT FROM soil_r."{x}"').fetchall()[0][0]
            except Exception as why:
                if SOIL == "v": print("soil", name, x, str(why)[:300], flush=True)
                continue
            if bad: print(f"SOIL: {bad} rows of {name}.{x} are others", flush=True)
            else: to[x] = e
        if to: c.execute(f"CREATE OR REPLACE {temp or ''}TABLE {name} AS SELECT * REPLACE ({', '.join(to.values())}) FROM {name}")
        # Below a NULL list or struct only Arrow leaves something, and a table that is made of it keeps that.
        types = {r[0]: r[1] for r in c.execute(f"DESCRIBE {name}").fetchall()}; deep = [x for x, t in types.items() if re.fullmatch(r"(?:STRUCT|MAP|INTEGER|BIGINT|SMALLINT|DOUBLE|VARCHAR|DATE|TIMESTAMP|BOOLEAN|\w+(?= (?:STRUCT|MAP|INTEGER|BIGINT|SMALLINT|DOUBLE|VARCHAR|DATE|TIMESTAMP|BOOLEAN)\b)|[ (),\[\]\d])+", t) and re.search(r"[(\[]", t)]
        if deep and n < 300_000 and not plain:
            t = c.execute("SELECT " + ", ".join(f'"{x}"' for x in deep) + f" FROM {name} ORDER BY rowid").to_arrow_table()
            for i, x in enumerate(deep): t = t.set_column(i, x, dirty(t.column(i)))
            c.register("soil__", t); got = {r[0]: r[1] for r in c.execute("DESCRIBE soil__").fetchall()}; deep = [x for x in deep if got[x] == types[x]]
            if deep: c.execute(f"CREATE OR REPLACE {temp or ''}TABLE {name} AS SELECT soil_t.* REPLACE ({', '.join(f'soil__."{x}" AS "{x}"' for x in deep)}) FROM {name} soil_t POSITIONAL JOIN soil__")
            c.unregister("soil__")
        # And so for the elements of lists and the fields of structs.
        to = {}
        for x, ty in [(r[0], r[1]) for r in c.execute(f"DESCRIBE {name}").fetchall()]:
            of = lambda f: f"""struct_extract("{x}", '{f}')"""; under = lambda e, t, v: f"""nullif(coalesce({e}, {v}::{t}), CASE WHEN {e} IS NULL THEN {v}::{t} END)"""; some = lambda q: "'" + str(q[0][0]).replace("'", "''") + "'" if q else ""
            try:
                if m := re.fullmatch(r"([A-Z][\w ]*(?:\(\d+,\d+\))?)\[\]", ty):
                    v = some(c.execute(f'SELECT z::VARCHAR FROM (SELECT unnest("{x}") AS z FROM {name}) WHERE z IS NOT NULL LIMIT 1').fetchall()); e = v and f"""list_transform("{x}", lambda z: {under('z', m[1], v)})"""
                elif re.fullmatch(r"STRUCT\((\w+ [A-Z][A-Z0-9_]*(, )?)+\)", ty):
                    fs = [f.split(" ") for f in ty[7:-1].split(", ")]; vs = [some(c.execute(f'SELECT {of(f)}::VARCHAR FROM {name} WHERE {of(f)} IS NOT NULL LIMIT 1').fetchall()) for f, _ in fs]
                    e = f"""CASE WHEN "{x}" IS NOT NULL THEN struct_pack({', '.join(f'{f} := ' + (under(of(f), t, v) if v else of(f)) for (f, t), v in zip(fs, vs))}) END"""
                else: continue
                if e and not (bad := c.execute(f'SELECT count(*) FROM (SELECT "{x}" AS soil_was FROM {name}) soil_l POSITIONAL JOIN (SELECT {e} AS soil_is FROM {name}) soil_r WHERE soil_was IS DISTINCT FROM soil_is').fetchall()[0][0]): to[x] = f'{e} AS "{x}"'
                elif e: print(f"SOIL: {bad} rows of {name}.{x} are others inside", flush=True)
            except Exception as why: SOIL == "v" and print("soil inside", name, x, str(why)[:300], flush=True)
        if to: c.execute(f"CREATE OR REPLACE {temp or ''}TABLE {name} AS SELECT * REPLACE ({', '.join(to.values())}) FROM {name}")
    except Exception as e: SOIL == "v" and print("soil", name, str(e)[:200], flush=True)
def dirty(x, at=lambda n: n // 2):
    """An Arrow column with a value of another row under each NULL, at every depth: under a NULL list lie elements, under a NULL struct fields, and under a NULL among those a value again."""
    import pyarrow as pa, pyarrow.compute as pc; T = pa.types; bits = lambda a: pa.array(a.is_valid().to_pylist(), pa.bool_()).buffers()[1]
    def below(a):
        t = a.type; n = len(a); deep = T.is_struct(t) or T.is_list(t) or T.is_large_list(t) or T.is_fixed_size_list(t) or T.is_map(t)
        if not n or T.is_null(t) or T.is_dictionary(t) or "view" in str(t).split("<")[0] or not deep and not 0 < a.null_count < n: return a
        there = [i for i, v in enumerate(a.is_valid().to_pylist()) if v]
        if not there: return a
        if not deep:
            some = [a[there[at(len(there))]] for _ in range(8 if T.is_large_string(t) or T.is_string(t) or T.is_binary(t) or T.is_large_binary(t) else 1)]; one = min(some, key=lambda v: len(v.as_py()) if len(some) > 1 else 0)
            # Not a long text under a million of them.
            if len(some) > 1 and len(one.as_py()) * a.null_count > 1 << 26: return a
            f = pc.fill_null(a, one); return a if f.offset else pa.Array.from_buffers(t, n, [bits(a), *f.buffers()[1:]])
        if a.nbytes / len(there) * n > 1 << 28: return a
        live = set(there); f = a.take(pa.array([i if i in live else there[(i + at(len(there))) % len(there)] for i in range(n)], pa.int64()))
        if f.offset: return a
        kids = [below(f.field(i)) for i in range(t.num_fields)] if T.is_struct(t) else [below(f.values)]
        return pa.Array.from_buffers(t, n, [bits(a), *([] if T.is_struct(t) or T.is_fixed_size_list(t) else f.buffers()[1:2])], children=kids)
    out = pa.chunked_array([below(a) for a in x.chunks], x.type)
    try: same = len(x) >= 5000 or repr(out.to_pylist()) == repr(x.to_pylist())
    except (OverflowError, ValueError): same = True  # days that Python has no name for
    if not same: print(f"SOIL: a column of {x.type} is another", flush=True)
    return out

SOIL = os.environ.get("SOIL", "")
def told_of(why, q):
    """What to print of a fault. Statements read from `corpus/` may be private, so of those it is only where the engine stopped and a sum to know the statement by."""
    try: hide = any("corpus" in a for a in sys.argv) or bool(re.search(r"corpus/|cases\.jsonl", open(sys.argv[0]).read()))
    except (OSError, IndexError, UnicodeDecodeError): hide = True
    if not hide: return f"CRASH: {why}\n   {q[:3000]}"
    at = re.match(r"INTERNAL Error: trap: \w+ in [\w.:<>$]+(?: at src/\w+\.blood:\d+)?", why)
    return f"CRASH: {at[0] if at else 'an internal error'}\n   a statement that is not shown, {len(q)} letters, {hashlib.sha256(q.encode()).hexdigest()[:12]}"
def steady():
    """A fault ends a connection for good, and all that is asked of it afterwards fails as well: 67 queries for one crash. So it is told once, as `CRASH`, with its message and what was asked (`told_of`), and
    before the next statement the connection gets a new one with the same tables and settings. A line with `CRASH` is always a failure, whatever the check itself makes of it.
    With SOIL=1 whatever tables a check makes in Monodons have values under their NULLs, and those of Arrow too; with SOIL=2 a view of a Parquet file becomes such a table."""
    b = sys.modules.get("monodons")
    if not b or hasattr(b, "crashes"): return
    b.crashes = 0; lib = b._lib; kind = b.DuckDBPyConnection; asked = {}; born = b.connect; check = lib.check; run = kind._run; lend = kind._lend; cursor = kind.cursor
    def told(code, connection=None):
        try: return check(code, connection)
        except b.InternalException as e: b.crashes += 1; print(told_of(str(e), asked.get(connection, "")), flush=True); raise
    def connect(*a, **k):
        c = born(*a, **k); c._again = lambda: born(*a, **k); c._past = []; c._stays = str((a or (k.get("database", ""),))[0]) not in ("", ":memory:"); return c
    def heal(c):
        up = getattr(c, "_up", None)
        if up is not None and up._handle in lib._lost: heal(up)
        new = cursor(up) if up is not None else c._again(); c._handle, c._session, new._handle = new._handle, new._session, 0; c._result = c._reading = None; c._registered = set(); past, c._past = c._past, []
        for what, x in past: c.register(what, x) if what else c.execute(*x)
    def _run(c, q, args=None):
        if SOIL == "2": q = SEEN.sub(r"\1TABLE", q) if isinstance(q, str) else q
        asked[c._handle] = str(q); r = run(c, q, args)
        if hasattr(c, "_past") and not re.match(r"[\s(]*(SELECT|WITH|FROM|VALUES|EXPLAIN|SUMMARIZE|DESCRIBE|DESC|SHOW|TABLE|PIVOT|UNPIVOT|COPY|EXPORT|CHECKPOINT)\b", str(q), re.I):
            if m := re.match(r'DROP TABLE IF EXISTS temp\."?(.*?)"?$', str(q)): c._past = [x for x in c._past if x[0].lower() != m[1].lower()]
            elif not c._stays or re.match(r"\s*(SET|PRAGMA|USE)\b", str(q), re.I): c._past.append(("", (q, args) if args else (q,)))
        return r
    def _lend(c, name, data):
        if SOIL and type(data).__name__ == "Table" and hasattr(data, "column_names"):
            for i, x in enumerate(data.columns): data = data.set_column(i, data.schema.names[i], dirty(x)) if x.null_count or x.type.num_fields else data
        r = lend(c, name, data)
        if hasattr(c, "_past"): c._past = [x for x in c._past if x[0].lower() != name.lower()] + [(name, data)]
        return r
    def of(c): n = cursor(c); n._up = c; n._past = []; n._stays = True; return n
    lib.check = told; b.connect = connect; kind._run = _run; kind._lend = _lend; kind.cursor = kind.duplicate = of
    def first(f):
        def again(c, *a, **k):
            if c._handle in lib._lost and (hasattr(c, "_again") or hasattr(c, "_up")): heal(c)
            r = f(c, *a, **k)
            if SOIL and a and isinstance(a[0], str) and not hasattr(c, "_soils") and f.__name__ == "execute":
                q = SEEN.sub(r"\1TABLE", a[0]) if SOIL == "2" else a[0]; made = MADE.findall(q); was = c._result
                if "COLLATE" in q.upper(): c._collates = True  # which Arrow does not know
                if made:
                    c._soils = True
                    try:
                        for temp, name in made: soil(c, name, temp, hasattr(c, "_collates"))
                    finally: del c._soils; c._result = was
            return r
        return again
    for n in ("execute", "sql", "query", "register", "unregister", "cursor", "duplicate", "table", "begin"): hasattr(kind, n) and setattr(kind, n, first(getattr(kind, n)))

def part(text):
    """`2/4` is the third of four parts: (2, 4). One that is not there would ask next to nothing and say that all is well."""
    k, n = map(int, text.split("/"))
    if not 0 <= k < n: sys.exit(f"there is no part {text}: the first of {n} is 0/{n}, the last {n - 1}/{n}")
    return k, n
def ready():
    steady()
    if MAC and shutil.disk_usage(tempfile.gettempdir()).free < 5e9: sys.exit("stopping: less than 5 GB of disk is free")
    for _ in range(90):  # others may be done soon
        if free_share() >= 0.2: return
        time.sleep(2)
    sys.exit("stopping: less than 20% of memory is available, and has been for three minutes")

def stop(p):
    try: os.killpg(p.pid, signal.SIGKILL)
    except (ProcessLookupError, PermissionError): pass  # already gone

def start(cmd, **kw): return subprocess.Popen(cmd, start_new_session=True, **kw)

def watch(p, why, idle=lambda: False, cap=None):
    """Stops `p` when it passes the cap or `idle` says so, noting which in `why`. Runs on its own thread."""
    def loop():
        while p.poll() is None:
            if footprint(p.pid) > (cap or GB) * 1e9: why.append("memory"); return stop(p)
            if idle(): why.append("timeout"); return stop(p)
            time.sleep(0.02)
    threading.Thread(target=loop, daemon=True).start()

def run(cmd, stdin=None, seconds=30, cap=None, env=None, room=2e9, check_exit=False):
    """(what stopped it or None, wall seconds, cpu seconds, peak MB, output). Stops it when less than `room` bytes of disk are left."""
    last.clear(); mine.last = {}
    with tempfile.TemporaryFile() as out:
        t = time.time(); p = start(cmd, stdin=stdin, stdout=out, stderr=subprocess.STDOUT, env=env); why = None; peak = high = 0
        while True:
            # Once it ended its counts are there until it is waited for.
            # Some macOS Python builds only expose wait4. Sample before it reaps the child.
            if not MAC or not hasattr(os, "waitid") or os.waitid(os.P_PID, p.pid, os.WEXITED | os.WNOWAIT | os.WNOHANG):
                tell(p.pid); pid, status, ru = os.wait4(p.pid, os.WNOHANG)
                if pid: break
            if MAC and why is None and shutil.disk_usage(tempfile.gettempdir()).free < room: why = "disk"; stop(p)
            tell(p.pid); peak = max(peak, footprint(p.pid)); high = high if MAC else max(high, highest(p.pid)); gone = time.time() - t
            if why is None and (peak > (cap or GB) * 1e9 or gone > seconds): why = "memory" if gone <= seconds else "timeout"; stop(p)
            time.sleep(0.0005 if gone < 0.2 else 0.005)
        p.returncode = os.waitstatus_to_exitcode(status)
        if why is None and check_exit and p.returncode != 0: why = "crash"
        out.seek(0)
        return why, time.time() - t, ru.ru_utime + ru.ru_stime, (ru.ru_maxrss if MAC else high) / 1e6, out.read()

def refusal(error):
    """Only errors of the SQL itself can be expected on both builds."""
    return error.partition(" Error: ")[0] in ("Binder", "Conversion", "Invalid Input", "Invalid Type", "Mismatch Type", "Not implemented", "Out of Range", "Parser", "Syntax")

def batch_record(out, expected, rows=5000):
    """One answer from `batch`. The CLI drains the result but prints only the first `rows` rows."""
    if not out.endswith(b"\x1e") or out.count(b"\x1e") != 1: return None
    try: head, *r = out[:-1].decode().split("\x1f")
    except UnicodeDecodeError: return None
    if head != expected and re.sub(r"^held [0-9]+ MB\n", "", head) != expected: return None
    if len(r) == 2 and r[0] == "error" and re.match(r"[A-Za-z ]+ Error: \S", r[1]): return r
    if len(r) != 6 or r[0] != "ok" or not all(re.fullmatch("[0-9]{1,20}", x) and int(x) < 2**64 for x in (r[1], r[5])): return None
    n = min(int(r[5]), rows)
    if r[4].count("\x1d") != n or (r[4] and not r[4].endswith("\x1d")): return None
    types = r[3].split("\x1c")
    if not all(types) or len(r[2].split("\x1c")) != len(types): return None
    if len(types) == 1:
        if "\x1c" in r[4]: return None
    elif any(row.count("\x1c") != len(types) - 1 for row in r[4].split("\x1d")[:-1]): return None
    return r
