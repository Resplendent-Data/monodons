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
    ("Darwin", "arm64"): ("macos-arm64", "67037f4b13d6e8eacfd9f320dac2a02f9f6fe393263bed06d02ba281db2d9ee1"),
    ("Linux", "aarch64"): ("linux-arm64", "657610f36a2c0b04148a651f2f1308f58ef304e11f2991a4b7e0ad2207db1bce"),
    ("Linux", "x86_64"): ("linux-x86_64", "6722f48ec0407017595c0539682077132385607710f1657e3766884a6483365b"),
}


def toolchain(dest):
    target, expected = TOOLCHAINS[platform.system(), platform.machine()]
    url = f"https://github.com/anomalyco/blood/releases/download/v0.0.28/blood-0.0.28-{target}.tar.gz"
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
