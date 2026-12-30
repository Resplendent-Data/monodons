"""Check the public synthetic benchmark snapshots against the harness and reference answers. usage: check_benchmarks.py [folder] [rows ...]
A billion rows take 8 GB of disk and some minutes to make again."""
import json
from pathlib import Path
import sys
import tempfile

import benchmark


SIZES = (10_000_000, 100_000_000, 1_000_000_000)


def check(folder, sizes):
    script = benchmark.digest(Path(benchmark.__file__))
    libraries = set()
    for size in sizes:
        data = json.loads((folder / f"{size}.json").read_bytes())
        if data["script_sha256"] != script or data["sql"] != benchmark.SQL:
            raise ValueError("Harness or queries changed")
        if (data["rows"], data["runs"], data["threads"], data["sql_memory_limit"],
                data["process_cap_gb"], data["deadline_seconds"]) != (
                size, 8, 2, "512MB", benchmark.CAP_GB, benchmark.DEADLINE):
            raise ValueError("Unexpected benchmark configuration")
        libraries.add(data["library_sha256"])
        with tempfile.TemporaryDirectory() as d:
            base = Path(d)
            answers = benchmark.generate(base, size)
            if {p.name: benchmark.digest(p) for p in base.glob("*.parquet")} != data["inputs"]:
                raise ValueError("Input hashes differ; check the PyArrow version")
        trials = iter(data["trials"])
        bad = 0
        for n in range(data["runs"]):
            for k, case in enumerate(benchmark.SQL):
                for slot in range(len(benchmark.ENGINES)):
                    engine = benchmark.ENGINES[(n + k + slot) % len(benchmark.ENGINES)]
                    trial = next(trials, None)
                    if not trial or (trial["case"], trial["engine"], trial["run"], trial["position"]) != (
                            case, engine, n + 1, slot + 1):
                        raise ValueError("Missing or out-of-order trial")
                    if trial["status"] != "ok":
                        bad += 1
                        continue
                    if trial["result_rows"] != len(answers[case]):
                        raise ValueError("Incomplete result")
                    for key in ("wall_ns", "cpu_ns", "peak_rss_bytes"):
                        if type(trial[key]) is not int or trial[key] <= 0:
                            raise ValueError("Missing or invalid measurement")
        if next(trials, None) is not None:
            raise ValueError("Unexpected extra trial")
        print(f"{size} rows, {len(data['trials'])} trials, {bad} failed")
    if len(libraries) != 1:
        raise ValueError("Results from different builds")


if __name__ == "__main__":
    check(Path(sys.argv[1] if len(sys.argv) > 1 else "site"), [int(n) for n in sys.argv[2:]] or SIZES)
