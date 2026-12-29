"""PEP 517 entry point for a native build from a source checkout."""
import os
from pathlib import Path
import platform
import subprocess
import sys


def build_wheel(wheel_directory, config_settings=None, metadata_directory=None):
    host = platform.system(), platform.machine()
    targets = {
        ("Darwin", "arm64"): ("macos-arm64", "dylib"),
        ("Linux", "x86_64"): ("linux-amd64", "so"),
        ("Linux", "aarch64"): ("linux-arm64", "so"),
    }
    if host not in targets or sys.version_info < (3, 12):
        raise RuntimeError("Monodons needs Python 3.12+ on Apple silicon or Linux x86-64-v3/arm64")
    target, ext = targets[host]
    env = os.environ.copy()
    if host[0] == "Darwin":
        env["MACOSX_DEPLOYMENT_TARGET"] = "15.0"
    else:
        libc, version = platform.libc_ver()
        if libc != "glibc" or tuple(map(int, version.split(".")[:2])) < (2, 36):
            raise RuntimeError("Monodons needs glibc 2.36 or newer")
    root = Path(__file__).resolve().parents[1]
    subprocess.run(["sh", "tools/py.sh"], cwd=root, env=env, check=True)
    # A locally built library can require a newer glibc than the distribution wheels.
    cmd = [sys.executable, "tools/wheel.py", f"build/libmonodons.{ext}", target, str(Path(wheel_directory).resolve())]
    if host[0] == "Linux" and version != "2.36":
        cmd.append("--local-linux")
    subprocess.run(cmd, cwd=root, check=True)
    wheel, = Path(wheel_directory).glob("monodons-*.whl")
    return wheel.name
