"""Writes src/arity.blood: how many arguments DuckDB's functions take. usage: arity.py
The catalogue counts optional parameters too, so the fewest is what DuckDB really binds."""
import re, duckdb
con = duckdb.connect(config={"memory_limit": "500MB", "threads": 1}); d = {}
for n, k, v in con.execute("SELECT function_name, len(parameters), varargs IS NOT NULL FROM duckdb_functions() WHERE function_type IN ('scalar','aggregate')").fetchall():
    lo, hi = d.get(n, (99, 0)); d[n] = (min(lo, k), 99 if v else max(hi, k))
def binds(n, k):
    try: con.execute(f"PREPARE p AS SELECT {n}({', '.join(['NULL'] * k)})"); return True
    except duckdb.Error as e: return "No function matches" not in str(e) and "does not exist" not in str(e)
out, fewer = [], []
for n, (a, b) in sorted(d.items()):
    if not re.fullmatch(r"[a-z_][a-z0-9_]*", n) or n.startswith(("__", "icu_", "collate_")): continue
    least = next((k for k in range(a) if binds(n, k)), a)
    if least < a: fewer.append(f"{n} {a}->{least}")
    out.append(f"{n}:{least}:{b}")
print(len(out), "functions; fewer than the catalogue says:", ", ".join(fewer))
open("src/arity.blood", "w").write(f"namespace monodons\n\n// DuckDB's functions with the fewest and the most arguments each takes, 99 for any number.\n// Written by tools/arity.py.\n\nconst ARITY: str = \"{' '.join(out)}\"\n")
