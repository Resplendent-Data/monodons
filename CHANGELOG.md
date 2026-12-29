# Release notes

## 0.3.0 · Developer preview

- Query Arrow and Parquet in Python, or embed the engine directly in a Blood workspace.
- Run `pip install monodons` on macOS 15+ with Apple silicon or Linux with glibc 2.36+, or build from a checkout with Python 3.12+ and Blood 0.0.26. The native and Python APIs remain provisional. Source distributions and editable installs are not supported yet.
- Run code that imports `duckdb` on Monodons by putting the bundled stand-in on the path. An installed wheel never changes what `import duckdb` means by itself.
- Give a coding agent the [skill](skills/monodons/SKILL.md): one file on installation, queries, embedding in Blood and the differences from DuckDB.
- Check installations with a standalone smoke test and compare synthetic workloads with DuckDB 2.0.1.
- Inspect the [benchmark methodology](docs/benchmarks.md) and [compatibility limits](docs/compatibility.md) before evaluating the preview.
