"""Writes src/listing.blood: what DuckDB says about its functions, types and settings, packed. usage: listing.py"""
import base64, compression.zstd as zstd, duckdb
from pathlib import Path
from preview_catalog import check_catalog
NUL, SEP, END, COL = "\x01", "\x02", "\x03", "\x05"
if duckdb.__version__ != "2.0.1" or duckdb.connect.__module__ != "_duckdb":
    raise SystemExit("Generate the catalog with DuckDB 2.0.1 and no import shim")
con = duckdb.connect()
def text(v): return NUL if v is None else "".join(text(x) + SEP for x in v) if isinstance(v, list) else str(v).lower() if isinstance(v, bool) else str(v)
def rows(q): return END.join(COL.join(map(text, r)) for r in con.execute(q).fetchall())
parts = [rows("SELECT * EXCLUDE (tags) FROM duckdb_functions()"), rows("SELECT * EXCLUDE (tags) FROM duckdb_types() WHERE database_name IN ('memory', 'system') AND type_name NOT IN ('INTEGER', 'STRUCT')")]
# Supplying these options at connection time changes the OIDs DuckDB assigns to built-ins.
con.execute("SET threads=2; SET memory_limit='512MB'")
parts.append(rows("""SELECT name, CASE
                   WHEN lower(name) = 'timezone' THEN 'UTC'
                   WHEN lower(name) IN ('secret_directory', 'home_directory', 'extension_directory',
                     'http_proxy', 'http_proxy_username', 'http_proxy_password', 'ca_cert_file') THEN ''
                   ELSE value END, description, input_type, scope, aliases FROM duckdb_settings()"""))
raw = "\x04".join(parts).encode(); z = zstd.compress(raw, 22)
source = f'''namespace monodons

// Made by tools/listing.py from DuckDB {duckdb.__version__}: the rows of duckdb_functions(), duckdb_types() and duckdb_settings(), zstd in base64.

pub const LISTING: str = "{base64.b64encode(z).decode()}"
'''
check_catalog(source.encode())
Path("src/listing.blood").write_text(source)
print(len(raw), "bytes,", len(z), "packed")
