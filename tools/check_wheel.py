"""Verify a wheel against the checkout, then exercise it in a new environment."""
import argparse
import base64
import csv
from email.parser import BytesParser
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import zipfile


def verify(path):
    version = re.search(r'^const VERSION: str = "(.+)"', Path("src/about.blood").read_text(), re.M)[1]
    info = f"monodons-{version}.dist-info"
    with zipfile.ZipFile(path) as z:
        metadata = BytesParser().parsebytes(z.read(f"{info}/METADATA"))
        assert metadata["Name"] == "monodons" and metadata["Version"] == version
        assert metadata["License-Expression"] == "Apache-2.0"
        licenses = {"LICENSE", "NOTICE", "src/parquet/LICENSE", "licenses/duckdb.txt",
                    "licenses/blood/LICENSE", "licenses/blood/THIRD-PARTY-NOTICES.md", "licenses/blood/UNICODE-LICENSE.txt"}
        assert set(metadata.get_all("License-File")) == licenses
        for item in licenses:
            assert z.read(f"{info}/licenses/{item}") == Path(item).read_bytes()
        record = f"{info}/RECORD"
        rows = list(csv.reader(z.read(record).decode().splitlines()))
        names = z.namelist()
        assert len(set(names)) == len(names) == len(rows)
        assert {name for name, _, _ in rows} == set(names)
        for name, digest, size in rows:
            if name == record:
                assert not digest and not size
                continue
            data = z.read(name)
            assert digest == "sha256=" + base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode()
            assert int(size) == len(data)
        library = "libmonodons.dylib" if sys.platform == "darwin" else "libmonodons.so"
        modules = {"__init__.py", "_connection.py", "_errors.py", "_lib.py", "_types.py"}
        assert set(names) == {
            record, f"{info}/METADATA", f"{info}/WHEEL",
            "monodons/shim/duckdb/__init__.py", "monodons/" + library,
            *(f"{info}/licenses/{item}" for item in licenses), *("monodons/" + item for item in modules),
        }
        for module in modules:
            assert z.read("monodons/" + module) == Path("python/monodons", module).read_bytes()
        assert z.read("monodons/shim/duckdb/__init__.py") == Path("python/shim/duckdb/__init__.py").read_bytes()
        native = z.read("monodons/" + library)
        assert native == Path("build", library).read_bytes()
        catalog = re.search(rb'LISTING: str = "([^"]+)"', Path("src/listing.blood").read_bytes())[1]
        assert catalog in native
        assert not re.search(rb"/(?:Users|home|var/folders|private/var)/", native)


def install(path, offline):
    env = {k: v for k, v in os.environ.items() if k not in {
        "PYTHONPATH", "PYTHONHOME", "MONODONS_LIB", "MONODONS_AS_DUCKDB",
    }}
    smoke = Path("tests/preview.py").resolve()
    recipes = Path("examples/python/recipes.py").resolve()
    with tempfile.TemporaryDirectory() as tmp:
        def run(*cmd, **extra):
            subprocess.run(cmd, check=True, cwd=tmp, env={**env, **extra})

        run(sys.executable, "-m", "venv", *(["--system-site-packages"] if offline else []), "env")
        python = str(Path(tmp, "env/bin/python"))
        run(python, "-m", "pip", "install", "--disable-pip-version-check", "--no-deps", "--no-index", str(path))
        if not offline:
            run(python, "-m", "pip", "install", "pyarrow==27.0.0", "duckdb==2.0.1")
        run(python, "-I", str(smoke))
        run(python, "-I", str(recipes))
        # The wheel must leave `import duckdb` alone until its stand-in is put on the path by name.
        for shim, expected in (("", "_duckdb"), ("1", "monodons._connection")):
            run(python, "-I", "-c", """
import sys, monodons
from pathlib import Path
if sys.argv[2]:
    sys.path.insert(0, str(Path(monodons.__file__).with_name("shim")))
import duckdb
from pathlib import Path
assert Path(monodons.__file__).resolve().is_relative_to(Path(sys.prefix).resolve())
assert duckdb.connect.__module__ == sys.argv[1]
assert duckdb.sql("SELECT 42").fetchall() == [(42,)]
""", expected, shim, MONODONS_AS_DUCKDB="1")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("wheel", type=Path)
    parser.add_argument("--offline", action="store_true", help="use the system's installed PyArrow and DuckDB")
    args = parser.parse_args()
    if not __debug__:
        sys.exit("Run wheel checks without Python optimization")
    verify(args.wheel)
    install(args.wheel.resolve(), args.offline)
    print(hashlib.sha256(args.wheel.read_bytes()).hexdigest(), args.wheel.name)
