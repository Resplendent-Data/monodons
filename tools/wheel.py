"""Packs the Python package and a built library into a wheel that pip and uv install, with nothing but Python itself. usage: wheel.py LIBRARY PLATFORM [FOLDER] [--local-linux] [--duckdb-hook]
PLATFORM is macos-arm64, linux-amd64 or linux-arm64. The stand-in for `import duckdb` comes along in monodons/shim; it is on nobody's path until PYTHONPATH names that folder,
so that both engines can run side by side. With --duckdb-hook the wheel also has a line that Python runs whenever it starts, which puts it there if MONODONS_AS_DUCKDB=1 is set."""
import base64, hashlib, os, re, sys, zipfile
options = [a for a in sys.argv[1:] if a.startswith("--")]; given = [a for a in sys.argv[1:] if not a.startswith("--")]
if not 2 <= len(given) <= 3 or not set(options) <= {"--local-linux", "--duckdb-hook"}: sys.exit(__doc__)
lib, where, out = given[0], given[1], given[2] if len(given) > 2 else "build/wheels"
top = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "python")
version = re.search(r'^const VERSION: str = "(.+)"', open(f"{top}/../src/about.blood").read(), re.M)[1]
# Debian 12 has glibc 2.36, the one Linux libraries are built against.
tag = {"macos-arm64": "macosx_15_0_arm64", "linux-amd64": "manylinux_2_36_x86_64", "linux-arm64": "manylinux_2_36_aarch64"}[where]
if "--local-linux" in options and where.startswith("linux-"):
    tag = tag.replace("manylinux_2_36_", "linux_")
head = open(lib, "rb").read(20)
kind = "macos-arm64" if head[:8] == b"\xcf\xfa\xed\xfe\x0c\x00\x00\x01" else {62: "linux-amd64", 183: "linux-arm64"}.get(int.from_bytes(head[18:20], "little")) if head[:6] == b"\x7fELF\x02\x01" else None
if kind != where: sys.exit(f"{lib} is for {kind}, not for {where}")
files = [(f"monodons/{'libmonodons.dylib' if where == 'macos-arm64' else 'libmonodons.so'}", lib)]
for name in ("__init__.py", "_lib.py", "_errors.py", "_connection.py", "_types.py", "shim/duckdb/__init__.py"):
    source = name if name.startswith("shim/") else f"monodons/{name}"
    files.append((f"monodons/{name}", f"{top}/{source}"))
info = f"monodons-{version}.dist-info"
notices = ["LICENSE", "NOTICE", "src/parquet/LICENSE", "licenses/duckdb.txt",
           "licenses/blood/LICENSE", "licenses/blood/THIRD-PARTY-NOTICES.md", "licenses/blood/UNICODE-LICENSE.txt"]
files.extend((f"{info}/licenses/{name}", f"{top}/../{name}") for name in notices)
about = """# Monodons

Monodons is an embedded analytical SQL engine written in Blood. It queries Parquet files and Arrow tables in your Python process and targets a subset of DuckDB 2.0.1 SQL and the DuckDB Python interface.

This is a developer preview. Run trusted SQL on trusted data, and back up persistent databases before trying a new build.

```python
import monodons
import pyarrow as pa

with monodons.connect(config={"threads": 2, "memory_limit": "512MB"}) as db:
    db.register("sales", pa.table({"amount": [10, 25, 40]}))
    print(db.execute("SELECT sum(amount) FROM sales WHERE amount > ?", [10]).fetchone())  # (65,)
```

Wheels support Python 3.12 and later on macOS 15+ (Apple silicon) and Linux with glibc 2.36+ (arm64, or x86-64-v3 with AVX2). Monodons is independent of DuckDB and of the `narwhals` dataframe library.
"""
LINKS = {"Homepage": "https://monodons.com", "Source": "https://github.com/Resplendent-Data/monodons", "Issues": "https://github.com/Resplendent-Data/monodons/issues", "Changelog": "https://github.com/Resplendent-Data/monodons/blob/main/CHANGELOG.md"}
fields = ["Metadata-Version: 2.4", "Name: monodons", f"Version: {version}", "Summary: Embedded analytical SQL engine for Parquet and Arrow, written in Blood", "Author: The Monodons Authors", "Keywords: sql,analytics,parquet,arrow,olap", *(f"Project-URL: {name}, {url}" for name, url in LINKS.items()),
          "Requires-Python: >=3.12", "Requires-Dist: pyarrow", "License-Expression: Apache-2.0", *(f"License-File: {name}" for name in notices),
          "Classifier: Development Status :: 3 - Alpha", "Classifier: Intended Audience :: Developers", "Classifier: Operating System :: MacOS :: MacOS X", "Classifier: Operating System :: POSIX :: Linux", "Classifier: Programming Language :: Python :: 3", "Classifier: Topic :: Database :: Database Engines/Servers",
          "Description-Content-Type: text/markdown"]
made = {f"{info}/METADATA": "\n".join(fields) + "\n\n" + about,
        f"{info}/WHEEL": f"Wheel-Version: 1.0\nGenerator: monodons\nRoot-Is-Purelib: false\nTag: py3-none-{tag}\n"}
# Python runs such a line at every start, before any other code. That is for deployments that build their own wheels and cannot set PYTHONPATH, never for a wheel others install.
if "--duckdb-hook" in options:
    made["monodons-as-duckdb.pth"] = 'import os, sys; os.environ.get("MONODONS_AS_DUCKDB") == "1" and sys.path.insert(0, os.path.join(sys._getframe(1).f_locals["sitedir"], "monodons", "shim"))\n'
os.makedirs(out, exist_ok=True); path = f"{out}/monodons-{version}-py3-none-{tag}.whl"; record = []
with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
    def put(name, data):
        # Always the same date, so that the same source gives the same file.
        x = zipfile.ZipInfo(name, (2026, 1, 1, 0, 0, 0)); x.external_attr = (0o755 if name.endswith((".so", ".dylib")) else 0o644) << 16; x.compress_type = zipfile.ZIP_DEFLATED; z.writestr(x, data)
        record.append(f"{name},sha256={base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b'=').decode()},{len(data)}")
    for name, file in sorted(files): put(name, open(file, "rb").read())
    for name, text in made.items(): put(name, text.encode())
    z.writestr(zipfile.ZipInfo(f"{info}/RECORD", (2026, 1, 1, 0, 0, 0)), "\n".join([*record, f"{info}/RECORD,,", ""]))
print(path, f"{os.path.getsize(path) / 1e6:.1f} MB")
