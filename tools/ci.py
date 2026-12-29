"""Build and test the preview in a clean CI environment. No uploads or publishing."""
import hashlib
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request


TOOLCHAINS = {
    ("Darwin", "arm64"): ("macos-arm64", "d057a989731a975d68da322a5cee546b72dff5a0553ae9a7df0bf3cdbe2bf028"),
    ("Linux", "aarch64"): ("linux-arm64", "5dfb7513c951b806aa32caf6c2bfedefd07e509571634624f5f27062ad219870"),
    ("Linux", "x86_64"): ("linux-x86_64", "48d8559540831112ae35d5699db990eec5176566eee8e3ac29505fd34e62c1e6"),
}


def toolchain(dest):
    target, expected = TOOLCHAINS[platform.system(), platform.machine()]
    url = f"https://github.com/anomalyco/blood/releases/download/v0.0.26/blood-0.0.26-{target}.tar.gz"
    archive = dest / "blood.tar.gz"
    with urllib.request.urlopen(url, timeout=90) as response, archive.open("wb") as out:
        shutil.copyfileobj(response, out)
    with archive.open("rb") as f:
        if hashlib.file_digest(f, "sha256").hexdigest() != expected:
            sys.exit("Unexpected Blood toolchain checksum")
    with tarfile.open(archive) as t:
        t.extractall(dest, filter="data")


def run(*cmd):
    subprocess.run(cmd, check=True)


def main():
    os.chdir(Path(__file__).resolve().parents[1])
    with tempfile.TemporaryDirectory() as tmp:
        dest = Path(tmp)
        toolchain(dest)
        os.environ["PATH"] = f"{dest}:{os.environ['PATH']}"
        os.environ["MACOSX_DEPLOYMENT_TARGET"] = "15.0"
        run("blood", "--version")
        lock = Path("package.lock").read_bytes()
        run("blood", "pkg", "fetch")
        run(sys.executable, "-m", "venv", str(dest / "env"))
        python = str(dest / "env/bin/python")
        run(python, "-m", "pip", "install", "pyarrow==27.0.0", "polars==2.2.0", "duckdb==2.0.1", "pytz")
        run(python, "-m", "pip", "wheel", "--no-deps", "--no-cache-dir", "-w", str(dest), ".")
        wheel, = dest.glob("monodons-*.whl")
        run(python, "tools/preview.py")
        subprocess.run([python, "tests/skill.py"], check=True, env={**os.environ, "PYTHONPATH": "python"})
        run("blood", "build", "monodons_demo.main", "-o", "build/demo")
        if subprocess.check_output(["build/demo"]) != b"0\n1\n2\n":
            sys.exit("Unexpected Blood example output")
        run(python, "tools/check_wheel.py", str(wheel))
        run(python, "tools/preview.py", "--full")
        if Path("package.lock").read_bytes() != lock:
            sys.exit("Build changed the lockfile")


if __name__ == "__main__":
    main()
