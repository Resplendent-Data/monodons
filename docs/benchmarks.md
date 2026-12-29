# Reproduce the Parquet benchmarks

Build the library and install the [differential dependencies](../README.md#differential-tests). Run from the repository root on a quiet machine:

```sh
for n in 10000 250000 1000000; do
  .venv/bin/python tools/benchmark.py --rows "$n" --runs 6 --out "build/$n.json"
done
```

The [harness](../tools/benchmark.py) refuses to overwrite a report. It saves each trial before continuing. Preserve failed attempts when retrying. A complete size has 108 trials: six queries, three engines, six repetitions. Each worker has a 15-second deadline and a 2 GB memory guard. Exit status is nonzero on failures. Keep failed trials out of rankings and show the reason.

The data generator uses deterministic integer arithmetic, 256 shops and eight zones. It writes Zstandard Parquet with 65,536-row groups. Python computes each expected result independently. Each engine must return every expected integer, in order. Integral Arrow decimals compare exactly to integers. This test does not compare physical types or field names.

Each fresh process imports its engine, runs one unrelated one-row query and materializes it as Arrow. Timings include planning and materializing the benchmark query as Arrow. Python comparison happens afterward. Monodons and DuckDB run SQL. Polars runs lazy expressions with streaming enabled. The latest-row query uses the maximum unique ID per shop in Polars and a row-number window in SQL. This compares ways to answer the same question, including their different plans.

The report records wall and process CPU nanoseconds, whole-process peak resident bytes through result materialization, engine versions, machine details and hashes. Peak RSS includes startup costs. The file cache is not flushed. `spill_bytes: null` means unmeasured. These runs exercise in-memory workloads over local files and cannot establish behavior on larger-than-memory inputs. Compare medians and inspect all trials before interpreting small differences.

## Where other engines win

Six queries cannot show every weakness. In wider private comparisons with Polars and DuckDB, Monodons was not first in these cases:

- Grouping or counting distinct values by text in Arrow memory: Polars can be 10–40% faster.
- Short scans of Arrow memory that take about a millisecond: Polars often starts sooner and uses less extra memory.
- Rows clustered in one Parquet row group: Monodons unpacks its columns one after another, so more threads help Polars more.
- Many threads on small inputs: DuckDB sometimes needs less memory.

## Inspect the reports

Serve the [site](../site/index.html) from the repository root with `python3 -m http.server --bind 127.0.0.1 --directory site 8000` and open `http://127.0.0.1:8000/`. The site reads the included JSON snapshots. It never sends your measurements anywhere.

With PyArrow 27.0.0, run `.venv/bin/python tools/check_benchmarks.py` to regenerate the inputs and check hashes, trial order, measurement fields and result counts for the included reports. To check your own three reports instead, add `build` as the last argument. The integrity check cannot reverify individual result values from timings alone; rerun the benchmark for that.
