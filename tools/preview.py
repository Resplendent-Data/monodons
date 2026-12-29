"""Check a local build on synthetic inputs. Run from the checkout: python tools/preview.py [--full]."""
import argparse
import ast
import os
from pathlib import Path
import re
import sys

import guard


def check(script, pattern, *args):
    # Some differential suites report differences in their summaries and still exit zero.
    env = dict(os.environ, PYTHONPATH=str(Path("python").resolve()), PYTHONNOUSERSITE="1")
    for key in ("PYTHONOPTIMIZE", "MONODONS_LIB", "ONLY", "FROM"):
        env.pop(key, None)
    # This process already guards the worker. Do not let a sweep start another process group.
    env["PQ_CHILD"] = "1"
    reason, _, _, _, output = guard.run(
        [sys.executable, script, *args], seconds=120, env=env, check_exit=True,
    )
    text = output.decode("utf-8", "replace")
    summary = re.fullmatch(pattern, text.rstrip().split("\n")[-1])
    if reason or not summary or re.search(r"CRASH|DIED|WRONG|FAULT|INVALID|too slow", text):
        print(text, file=sys.stderr)
        sys.exit(f"{script}: {reason or 'unexpected result'}")
    print(summary[0], flush=True)
    return summary


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--full", action="store_true", help="add Python API, Arrow and Parquet differential tests")
    args = parser.parse_args()
    os.chdir(Path(__file__).resolve().parents[1])
    if args.full:
        import duckdb
        if duckdb.__version__ != "2.0.1" or duckdb.connect.__module__ != "_duckdb":
            sys.exit("The full suite needs DuckDB 2.0.1 with all import switches off.")
    check("tests/preview.py", r"^Monodons preview OK: .+$")
    if args.full:
        check("tools/apicheck.py", r"700 walks, 6971 steps, 3 refused there only, 23 known, 0 differ", "700", "1")
        arrow = check("tools/arrowcheck.py", r"40 tables, (\{.+\})", "40", "1")
        if ast.literal_eval(arrow[1]) != {
            "tables": 40, "columns": 227, "asked": 1450, "given back": 256,
            "taken in turns": 120, "another error": 2, "ONLY MONODONS column": 3,
        }:
            sys.exit("Arrow coverage or outcomes changed; review the differences.")
        check("tools/codeccheck.py", r"^84 files, 0 differ$", "12", "1")
