"""Writes src/accents.blood: which characters are others with a mark, as DuckDB's strip_accents has it. usage: accents.py"""
import duckdb
con = duckdb.connect(config={"memory_limit": "500MB", "threads": 1})
cps = [i for i in range(0x80, 0x110000) if not 0xD800 <= i < 0xE000]
d = {i: s for i, s in con.execute("SELECT i, strip_accents(chr(i)) FROM (SELECT unnest(?) i)", [cps]).fetchall() if s != chr(i)}
assert all(len(s) <= 1 for s in d.values())
# Runs of characters whose plain ones follow each other too: first, last, how far apart. Marks go away: their plain one is 0.
runs = []
for i in sorted(d):
    to = ord(d[i]) if d[i] else 0
    if runs and runs[-1][1] == i - 1 and (runs[-1][2] == to if to == 0 or runs[-1][2] == 0 else False): runs[-1][1] = i
    elif runs and runs[-1][1] == i - 1 and runs[-1][2] == to: runs[-1][1] = i
    else: runs.append([i, i, to])
flat = ", ".join(str(x) for r in runs for x in r)
open("src/accents.blood", "w").write(f"""namespace monodons

// Characters that are another one with a mark: from, to and the plain one, or 0 for a mark on its own.
// Written by tools/accents.py.

const ACCENTS: [u32; {len(runs) * 3}] = [{flat}]
/// The character without its mark, or 0 when it is only a mark.
fn plain_char(c: u32) -> u32 {{
    let lo: u64 = 0
    let hi: u64 = {len(runs)}
    while lo < hi {{
        let m = (lo + hi) / 2
        if c < ACCENTS[3 * m] {{ hi = m }} else if c > ACCENTS[3 * m + 1] {{ lo = m + 1 }} else {{ return ACCENTS[3 * m + 2] }}
    }}
    c
}}
""")
print(len(d), "characters in", len(runs), "runs")
