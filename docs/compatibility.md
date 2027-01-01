# Compatibility in 0.3.5

Monodons is independent software. DuckDB 2.0.1 is the comparison target. Run your own trusted examples on both engines before relying on matching behavior.

- **SQL:** analytical selects, joins, grouping, windows, common scalar functions, table changes and transactions are implemented. Coverage varies by expression, type and option. DuckDB extensions and their functions are outside the compatibility target. Catalog entries describe the reference dialect; an entry does not guarantee an implementation.
- **Results:** use a complete `ORDER BY`, including a tie breaker, when comparing row order. Hashes, floating-point reductions, some math functions, error timing and diagnostics can differ. A transaction can establish its snapshot at a different statement.
- **Files:** use Parquet for interchange. Monodons database files have a separate format. Back them up before upgrades. Deleted data can remain in the file. Export an explicit selection when sharing rows.
- **Broken CSV files:** `ignore_errors = true` skips lines with too few or too many values, as in DuckDB. A line whose quotes end in the middle of a value raises an error that names the line, because DuckDB skips good lines after it without saying so.
- **Python:** use the [documented subset](python.md). Check for missing methods, different type conversions and changes in reader lifetime. The optional [stand-in for `duckdb`](../README.md#run-existing-duckdb-code) replaces that module for the whole process. It cannot add unsupported behavior.
- **Blood:** the [workspace example](../examples/blood/README.md) uses the native API and requires FFI. The compiler is pre-alpha. Rebuild with the pinned toolchain when changing the engine.
- **Remote reads:** HTTP and S3-compatible Parquet reads need nothing further on macOS. On Linux, `https://` and S3 over TLS load the system's OpenSSL 3 (`libssl.so.3`), which Debian 12, Ubuntu 24.04 and the official Python images include; without it only plain `http://` works. Certificates come from the system or from `ca_cert_file`, TLS 1.2 is the oldest version accepted there, proxies must be `http://` ones, and host names with letters outside ASCII have to be written in their `xn--` form. Servers must support byte ranges. Keep credentials out of SQL, traces and reports. File metadata can be reused across statements; disable `enable_external_file_cache` if your application requires it.

## What the checks mean

The quick test checks expected answers without DuckDB. The full suite uses pinned dependencies and deterministic synthetic cases. Its current baseline includes 23 known API cases and three accepted by Monodons alone. In Arrow tests both engines raised different errors twice and Monodons accepted three additional column inputs. The full suite checks those counts. Equal counts alone cannot prove that every refusal is the same. A passed run establishes coverage of these examples only.
