"""Writes src/sigs.blood: what arguments each DuckDB function takes, so that a call it would refuse is refused before it runs."""
import collections, re, duckdb
ONE = {"VARCHAR": "s", "BLOB": "b", "BOOLEAN": "o", "DATE": "d", "TIME": "m", "TIME WITH TIME ZONE": "T", "INTERVAL": "v", "JSON": "j", "HUGEINT": "h", "UHUGEINT": "H", "BIT": "B", "DECIMAL": "n", "DOUBLE": "f", "FLOAT": "f", "LAMBDA": "L", "TUPLE": "S", "ANY": "*", "T": "*", "K": "*", "V": "*", "TIMESTAMP WITH TIME ZONE": "z", "TIMESTAMPTZ_NS": "z", "TIME_NS": "m"}
def letter(t):
    if t is None: return "*"
    if m := re.fullmatch(r"(.*)\[\w*\]", t): x = letter(m[1]); return x and "[" + x
    if re.fullmatch(r"U?(TINY|SMALL|BIG)?INT(EGER)?", t): return "i"
    if re.fullmatch(r"TIMESTAMP(_\w+)?", t): return "t"
    if t.startswith("MAP("): return "M"
    if t.startswith(("STRUCT", "TUPLE")): return "S"
    return ONE.get(t)  # None: a type Monodons does not have
sigs = collections.defaultdict(dict)
for n, k, p, v, names, body in duckdb.connect().execute("SELECT function_name, function_type, parameter_types, varargs, parameters, macro_definition FROM duckdb_functions() WHERE function_type IN ('scalar', 'aggregate', 'macro')").fetchall():
    if not re.fullmatch(r"[a-z][a-z0-9_]*", n): continue
    if k == "macro": sigs[n]["*" * len(names)] = 1; continue
    ts = [letter(t) for t in p or []]
    if None in ts or v and not letter(v): continue
    sigs[n]["".join(ts) + ("+" + letter(v) if v else "")] = 1
# What a macro hands to a function that takes a list has to be one.
for n, p, body in duckdb.connect().execute("SELECT function_name, parameters, macro_definition FROM duckdb_functions() WHERE function_type = 'macro' AND macro_definition LIKE 'list_aggr(%'").fetchall():
    if len(p) == 1: sigs[n] = {"[*": 1}
sigs["array_extract"]["M*"] = 1  # `m['key']` is parsed into this
sigs["reservoir_quantile"] |= {k: 1 for q in sigs["reservoir_quantile"] for k in (q[:-1], q[0])}  # how many rows to keep may be left out, and the share too
sigs["to_base"]["ii"] = 1; sigs["array_to_string_comma_default"]["*"] = 1
for n in ("json_object", "json_array", "row_to_json", "json_serialize_sql", "json_serialize_plan"): sigs.pop(n, None)  # read by the session itself, or free in what they take
for n in ("array_pop_back", "array_pop_front"): sigs[n] = {"[*": 1, "s": 1}
for n in ("array_reverse", "list_reverse"): sigs[n] = {"[*": 1}
for n in ("list_append", "array_append", "array_push_back"): sigs[n] = {"[**": 1}
for n in ("list_prepend", "array_prepend"): sigs[n] = {"*[*": 1}
sigs["array_push_front"] = {"[**": 1}
sigs["html_escape"] = {"s": 1, "so": 1}  # of an extension that DuckDB loads when it is asked for
rows = [f'    ("{n}", "{" ".join(sorted(s))}"),' for n, s in sorted(sigs.items())]
names = collections.defaultdict(dict)
for n, ps in duckdb.connect().execute("SELECT function_name, parameters FROM duckdb_functions() WHERE function_type IN ('scalar', 'aggregate', 'window') AND len(parameters) > 0 ORDER BY ALL").fetchall():
    if re.fullmatch(r"[a-z][a-z0-9_]*", n): names[n][" ".join(re.sub(r"\(.*", "", p) for p in ps)] = 1
names["if"]["a b c"] = 1
params = [f'    ("{n}", "{"|".join(sorted(s, key=lambda x: (x.count(" "), x)))}"),' for n, s in sorted(names.items())]
open("src/sigs.blood", "w").write(f'''namespace monodons

// Written by tools/sigs.py from DuckDB's own list of functions: do not edit.
//
// Each word is one way to call the function, a letter per argument: i integer, h HUGEINT, H UHUGEINT, B BIT, n DECIMAL, f float, s text,
// b BLOB, o BOOLEAN, d DATE, t TIMESTAMP, z TIMESTAMPTZ, m TIME, T TIMETZ, v INTERVAL, j JSON, S struct, M map, L lambda, * anything,
// [x list of x. What follows a + may come any number of times.
const SIGS: [(str, str); {len(rows)}] = [
''' + "\n".join(rows) + f"""
]

/// What the parameters of each function are called, for every number of them.
const PARAMS: [(str, str); {len(params)}] = [
""" + "\n".join(params) + "\n]\n")
print(len(rows), "functions,", sum(map(len, rows)), "bytes")
