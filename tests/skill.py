"""Check that skills/monodons/SKILL.md still describes this engine. Run with Monodons on the path: python tests/skill.py"""
import contextlib
import io
import json
import os
from pathlib import Path
import re
import tempfile

import monodons
import pyarrow as pa

ROOT = Path(__file__).resolve().parents[1]
TEXT = (ROOT / "skills/monodons/SKILL.md").read_text()


def blocks(language):
    return re.findall(rf"^```{language}\n(.*?)^```$", TEXT, re.M | re.S)


def samples():
    """Run each Python sample. What a line prints stands in the comment behind it."""
    for code in blocks("python"):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            exec(code, {})
        assert out.getvalue().splitlines() == re.findall(r"\)  # (.+)$", code, re.M), out.getvalue()


def claims():
    """What the skill says works, and what it says fails. Take a line out of its table when the engine learns it."""
    db = monodons.connect()
    frame = pa.table({"x": [1, 2]})
    db.register("t", frame)
    for sql, args, rows in [
        ("SELECT x FROM t WHERE x = ANY(?)", [[1, 5]], [(1,)]),
        ("SELECT $a + $b", {"a": 1, "b": 2}, [(3,)]),
        ("COPY t TO 'out.csv' (HEADER)", None, [(2,)]),
        ("COPY t TO 'out.json'", None, [(2,)]),
        ("SELECT sum(x) FROM read_csv('out.csv')", None, [(3,)]),
        ("SELECT sum(x) FROM read_json('out.json')", None, [(3,)]),
        ("INSTALL spatial", None, []),
        ("LOAD spatial", None, []),
        ("CREATE MACRO next_one(a) AS a + 1", None, []),
        ("SELECT next_one(1)", None, [(2,)]),
    ]:
        assert db.execute(sql, args).fetchall() == rows, sql
    for sql in ("DESCRIBE t", "SUMMARIZE t", "EXPLAIN SELECT * FROM t"):
        assert db.execute(sql).fetchall(), sql
    for sql in (
        "SELECT * FROM frame", "SELECT ST_Point(1, 2)", "CREATE SECRET (TYPE s3)",
        "COPY t TO 's3://bucket/t.parquet' (FORMAT parquet)", "EXPORT DATABASE 'all'",
    ):
        try:
            db.execute(sql).fetchall()
        except monodons.Error:
            continue
        raise AssertionError(f"works now: {sql}")
    try:
        db.create_function("f", lambda a: a, ["BIGINT"], "BIGINT")
    except monodons.NotImplementedException:
        pass
    else:
        raise AssertionError("works now: create_function")
    relation = db.sql("SELECT * FROM t")
    for owner, names in ((db, ["read_csv", "fetchnumpy"]), (monodons, ["read_parquet"]), (relation, ["show", "write_csv", "describe", "explain"])):
        for name in names:
            assert not hasattr(owner, name), f"exists now: {name}"
    # A cursor sees tables, but neither registered data nor temporary tables of another.
    db.execute("CREATE TABLE kept AS FROM t")
    db.execute("CREATE TEMP TABLE passing AS FROM t")
    with db.cursor() as cursor:
        assert cursor.execute("SELECT count(*) FROM kept").fetchall() == [(2,)]
        for name in ("t", "passing"):
            try:
                cursor.execute(f"SELECT * FROM {name}")
            except monodons.CatalogException:
                continue
            raise AssertionError(f"a cursor sees {name} now")
    db.execute("COPY t TO ? (FORMAT parquet)", ["it's.parquet"])
    relation.write_parquet("out.parquet")
    assert db.read_parquet("it's.parquet").fetchall() == db.read_parquet("out.parquet").fetchall() == [(1,), (2,)]
    assert db.execute("SELECT count(*) > 0 FROM duckdb_functions() WHERE function_name = 'st_geomfromwkb'").fetchone() == (True,)
    first = db.execute("SELECT 1")
    db.execute("SELECT 2").fetchall()
    assert first.fetchall() == []


def files():
    """The Blood sample is the example that the build tests, and the addresses are those of the index."""
    example = ROOT / "examples/blood"
    if not example.exists():
        example = ROOT.parent / "examples/blood"
    package, main = blocks("blood")[1:]
    assert package == (example / "package.blood").read_text().replace("monodons_demo", "app").replace('"../.."', '"../monodons"')
    assert main == (example / "src/main.blood").read_text().replace("monodons_demo", "app")
    index = json.loads((ROOT / "docs/index.json").read_text())
    address = re.search(r"https://\S+PLATFORM\.whl", TEXT)[0]
    platforms = re.findall(r"^\| .+ \| `(m\w+)` \|$", TEXT, re.M)
    assert {address.replace("PLATFORM", p) for p in platforms} == set(index["wheels"].values())
    assert f"version {index['version']}," in TEXT and f'toolchain: "{index["blood"]}"' in TEXT and f"--branch v{index['version']} " in TEXT


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("Run without Python optimization")
    files()
    with tempfile.TemporaryDirectory() as tmp:
        os.chdir(tmp)
        samples()
        claims()
        os.chdir(ROOT)
    print("The skill describes this engine")
