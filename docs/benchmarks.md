# Reproduce the Parquet benchmarks

Build the library and install the [differential dependencies](../README.md#differential-tests). Run from the repository root on a quiet machine:

```sh
uv pip install pandas==3.1.2
for n in 10000000 100000000 1000000000; do
  .venv/bin/python tools/benchmark.py --rows "$n" --out "build/$n.json"
done
```

A billion rows take 8 GB of disk and about half an hour. `--data FOLDER` keeps the inputs, and with `--minutes N` the [harness](../tools/benchmark.py) stops after that long; the same command then goes on where it stopped. It saves each trial before continuing, and refuses to add to a report that was measured in another way. A complete size has 192 trials: six queries, four engines, eight repetitions. Each worker has a deadline of 120 seconds and is stopped at 32 GB. An engine that runs out of memory gets the status `memory`, and its remaining trials of that query carry `repeated: false` instead of filling the machine again. Any other failure makes the exit status nonzero. Keep failed trials out of rankings and show the reason.

The data generator uses deterministic integer arithmetic, 256 shops and eight zones. It writes Zstandard Parquet with 65,536-row groups. The generator computes each expected result itself, without any of the engines. Each engine must return every expected integer, in order. Integral Arrow decimals compare exactly to integers. This test does not compare physical types or field names.

Each fresh process imports its engine, runs one unrelated one-row query and materializes it as Arrow. Timings include planning and materializing the benchmark query as Arrow. Python comparison happens afterward. Monodons and DuckDB run SQL. Polars runs lazy expressions with streaming enabled. pandas runs eagerly, reads only the columns a query needs, and gives the filter to its Parquet reader. This compares ways to answer the same question, including their different plans.

The latest-row query uses `arg_max` with `GROUP BY` in both SQL engines, `max_by` in Polars and `idxmax` in pandas. These are the fastest ways we found that do not count on the file being in order of `id`. Until 31 December 2026 both SQL engines ran a row-number window instead. At 100 million rows that takes DuckDB 1.8 times as long as `arg_max`, and Monodons 1.04 times.

The other queries are written the plain way for every engine, and tuning by hand can change the picture. Adding up sales by shop before the join takes 0.15 s in Monodons, 0.23 s in Polars, 0.29 s in DuckDB and 0.61 s in pandas at 100 million rows, so Polars tuned this way is as fast as Monodons with the plain join. pandas uses its default column types: Arrow-backed ones take 19% less time for the distinct buyers and 67% more for the join.

The report records wall and process CPU nanoseconds, whole-process peak resident bytes through result materialization (physical memory, so not what macOS compressed), engine versions, machine details and hashes. Peak RSS includes startup costs. Each trial reads the inputs once beforehand, so that they are in the file cache. `spill_bytes: null` means unmeasured. These runs exercise in-memory workloads over local files and cannot establish behavior on larger-than-memory inputs. Compare medians and inspect all trials before interpreting small differences.

## Where other engines win

In the included reports of Monodons 0.3.5, Monodons leads all six Parquet queries in wall time, processor time and peak memory at 10 million, 100 million and 1 billion rows.

Six integer queries cannot show every weakness. We also race the three engines privately on the queries of TPC-H, ClickBench and db-benchmark, each on a small and a big input, from Parquet and from Arrow memory. These are not official results of those benchmarks. They were measured with 0.3.4, which 0.3.5 changes by one fix to window frames. Of 320 races at two threads, Monodons 0.3.4 is fastest in 286, within 2% of the fastest in 7 and behind Polars in 27. It is behind DuckDB in none.

Where other engines win:

- ClickBench: Polars is up to 23% faster at some counts by text or by user, and at an average and a lookup in Parquet, where it used more than the two threads it was given. It is also 24% faster on one TPC-H query.
- Short scans of Arrow memory: nine of the 27 take Monodons less than a millisecond. Polars can take half that time.
- Peak memory: DuckDB or Polars needs less in 68 of the 320 races, by more than 10 MB in two.
- Whole tables: Polars returns an Arrow table it was given without copying it, where Monodons takes 54 ms for 10 million rows. Sorting all columns of such a table by a random number takes Monodons 6% longer than Polars, and keeping the half of a column that passes a filter 41% longer.
- CSV: Polars counts the lines of a file of 313 MB in 16 ms, Monodons in 25 ms, with 334 MB against 13 MB of memory. Monodons unpacks a gzipped file in memory as a whole: the same rows take it about 650 MB, Polars 256 MB and DuckDB 110 MB.
- Single operations at a million rows: DuckDB is faster at `INTERSECT` with a small right side (1.6 ms against 7.6 ms), at `approx_count_distinct` by group, where Monodons counts exactly, at `unnest`, and at `pow`, `ln`, `log2`, `log10` and `sign`, which take Monodons 1.6 to 1.9 times the processor cycles.
- Rows clustered in one Parquet row group: Monodons unpacks its columns one after another, so more threads help Polars more.
- Many threads on small inputs: DuckDB sometimes needs less memory.

## Inspect the reports

Serve the [site](../site/index.html) from the repository root with `python3 -m http.server --bind 127.0.0.1 --directory site 8000` and open `http://127.0.0.1:8000/`. The site reads the included JSON snapshots. It never sends your measurements anywhere.

With PyArrow 27.0.0, run `.venv/bin/python tools/check_benchmarks.py` to regenerate the inputs and check hashes, trial order, measurement fields and result counts for the included reports. To check your own three reports instead, add `build` as an argument, and after it the row counts you want. The integrity check cannot reverify individual result values from timings alone; rerun the benchmark for that.
