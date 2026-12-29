"""Writes src/marks.blood: the Unicode tables for NFC and for telling where one visible character ends. usage: marks.py
What belongs together is asked of DuckDB, whose Unicode is older than Python's and Blood's."""
import duckdb, unicodedata as u
con = duckdb.connect(); con.execute("CREATE TABLE t AS SELECT i::INT AS i, chr(i::INT) AS c FROM range(1, 1114112) r(i) WHERE i NOT BETWEEN 55296 AND 57343")
def one(text): return {i for i, in con.execute(f"SELECT i FROM t WHERE length_grapheme({text}) = 1").fetchall()}
cps = [i for i in range(0x110000) if not 0xD800 <= i < 0xE000]
def runs(f):
    out = []
    for i in cps:
        v = f(i)
        if not v: continue
        if out and out[-1][1] == i - 1 and out[-1][2] == v: out[-1][1] = i
        else: out.append([i, i, v])
    return out
after = one("'a' || c"); face = "'\U0001F469'"; ka, virama = "'\u0915'", "'\u094D'"
extend = after & one(f"{face} || c || chr(8205) || {face}"); prepend = one("c || 'a'"); plain = one("c || chr(769)")
picture = one(f"{face} || chr(8205) || c") - after; consonant = one(f"{ka} || {virama} || c") - after; linker = one(f"{ka} || c || {ka}")
inside = after & one(f"{ka} || {virama} || c || {ka}")
ccc = runs(lambda i: u.combining(chr(i)) if i in after else 0)
KINDS = ["", "extend", "spacing", "prepend", "control", "picture"]
def kind(i):
    """What a character does to the one before or after it, and four bits up what it does between Indic consonants."""
    if i == 0: return 4
    k = 1 if i in extend and i != 0x200D else 2 if i in after and i != 0x200D else 3 if i in prepend else 4 if i not in plain else 5 if i in picture else 0
    return k + 16 * (3 if i in linker else 1 if i in consonant else 2 if i in inside else 0) if i != 0x200D else 6 + 32
ext = runs(kind)
dec = {}
for i in (c for c in cps if not 0xAC00 <= c <= 0xD7A3):
    d = u.decomposition(chr(i))
    if d and not d.startswith("<"): dec[i] = [int(x, 16) for x in d.split()]
flat = [x for i in sorted(dec) for x in [i, dec[i][0], dec[i][1] if len(dec[i]) > 1 else 0]]
com = sorted((v[0], v[1], i) for i, v in dec.items() if len(v) == 2 and u.normalize("NFC", chr(i)) == chr(i))
cased = runs(lambda i: (chr(i) + "a").title().endswith("a"))
title = [(i, chr(i).title()) for i in cps if chr(i).title() != chr(i).upper() or len(chr(i).title()) > 1]
def arr(name, xs): return f"const {name}: [u32; {len(xs)}] = [{', '.join(map(str, xs))}]\n"
open("src/marks.blood", "w").write("namespace monodons\n\n// Unicode tables, written by tools/marks.py. Runs are first, last, value.\n\n"
    + "/// How marks are ordered: their combining class.\n" + arr("CLASSES", [x for r in ccc for x in r])
    + "/// Which characters stay together, as `graphemes` reads it: what one does to its neighbours, and sixteen times what it does between Indic consonants.\n" + arr("BOUNDS", [x for r in ext for x in r])
    + "/// Characters that are one or two others: itself, the first, the second or 0.\n" + arr("PARTS_OF", flat)
    + "/// Pairs that are written as one: the first, the second, the whole.\n" + arr("WHOLES", [x for r in com for x in r])
    + "/// Letters that have a case, after which a word goes on in small letters.\n" + arr("CASED", [int(x) for r in cased for x in r])
    + "/// Letters that start a word in another way than their capital: itself, then up to three.\n" + arr("TITLES", [x for i, t in title for x in [i, *([ord(c) for c in t] + [0, 0])[:3]]]))
print(len(cased), len(title), len(ccc), len(ext), len(dec), len(com))
