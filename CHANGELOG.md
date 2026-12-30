# Release notes

## 0.3.1 · Developer preview

- Linux no longer needs libcurl. Monodons now sends its own HTTP requests and uses the system's OpenSSL 3 for TLS, which Debian 12, Ubuntu 24.04 and the official Python images already have. In our tests, reading 300 small files over HTTPS takes 18% to 35% less time than in 0.3.0. On Linux, only `http://` proxies are supported.
- On Linux, small reads from servers that send the header and the body of an answer separately, as Python's `http.server` does, no longer wait 40 ms each.
- Answers with malformed headers or chunk sizes end in an error on Linux instead of being read as far as they go.
- A process forked while other threads read remote files no longer hangs on its own remote reads.
- `NO_PROXY=*` is honoured on macOS too.
- `SET parquet_prefetch_column_gap` works as in DuckDB: it says how many unneeded bytes may be read to save a request.

## 0.3.0 · Developer preview

- Query Arrow and Parquet in Python, or embed the engine directly in a Blood workspace.
- Run `pip install monodons` on macOS 15+ with Apple silicon or Linux with glibc 2.36+, or build from a checkout with Python 3.12+ and Blood 0.0.26. The native and Python APIs remain provisional. Source distributions and editable installs are not supported yet.
- Run code that imports `duckdb` on Monodons by putting the bundled stand-in on the path. An installed wheel never changes what `import duckdb` means by itself.
- Give a coding agent the [skill](skills/monodons/SKILL.md): one file on installation, queries, embedding in Blood and the differences from DuckDB.
- Check installations with a standalone smoke test and compare synthetic workloads with DuckDB 2.0.1.
- Inspect the [benchmark methodology](docs/benchmarks.md) and [compatibility limits](docs/compatibility.md) before evaluating the preview.
