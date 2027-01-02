# Release notes

## 0.3.6 · Developer preview

This release is about large inputs. We wrote 28 queries over 100 million rows: groupings, joins, windows, sorts, distinct counts and exports. With 12 threads and 8 GB they take 16.4 s together, where 0.3.5 took 41.0 s, and 27 of them take less than a second, where 16 did. The other one sorts all rows into a file. With two threads and 512 MB they take 74.6 s instead of 153.0 s. None is slower there; with 12 threads one of them, a grouping by text, takes 7% longer. Times below are for 12 threads and 8 GB on an Apple M4 Max, as the median of three runs.

Smaller inputs gain less. 34 other queries over 30 million rows in Arrow memory take 4.0 s together instead of 10.6 s with 12 threads, and 16.4 s instead of 28.7 s with two. Over 10 million rows they take about 8% less.

- `ORDER BY` of more rows than fit in memory reads the first rows to learn where to cut the order into ranges, and then sends each row to its range. Rows are written and read once, instead of being merged from sorted runs. Sorting 100 million rows into a Parquet file takes 2.7 s instead of 6.9 s.
- Window functions over the same rows share their frames, move each row once and keep only what they need of it. `lag` by buyer takes 0.72 s instead of 2.5 s, and a moving range of 30 days 0.67 s instead of 2.8 s.
- `count(DISTINCT)` by group sets one bit for each pair where the Parquet file says how far the numbers reach. Three of them by town take 0.81 s instead of 3.2 s.
- `count(DISTINCT)`, `median` and `list` by group find out early whether their values will fit in memory, and choose their way once. Before, some went to the temporary file halfway. Two distinct counts by 256 groups over 30 million rows in Arrow take 0.12 s instead of 2.5 s.
- Groupings stop growing tables that will not hold all groups, leave rows where they are when nearly each of them is a group, and give repeated texts numbers that all threads share. What is grouped by the key of the join or window before it is grouped part by part, without going to disk again. The top ten buyers by month and town take 0.54 s instead of 3.3 s.
- Joins: a side whose Parquet file is in the order of the key is read a stretch at a time and never goes to the temporary file. A table joined with groups of its own rows is read once. An `ASOF JOIN` takes 0.84 s instead of 2.7 s.
- `COPY ... TO` Parquet packs its row groups on all threads while the rows are still being made.
- Gzipped CSV files are unpacked a block at a time, and may be longer than 4 GB. Counting 10 million rows of one takes a process of 71 MB, where 0.3.5 took 417 MB. Gzipped JSON files are no longer unpacked twice.
- A query gives back its memory on another thread when it is done, so large ones end some milliseconds sooner.
- What costs more: groupings of 10 million rows in which nearly each row is a group take up to half more memory where there is plenty. One of our own queries, a grouping over three joins, takes up to 219 MB instead of 88 MB under a limit of 512 MB. With 12 threads, `list` by millions of groups takes up to a fifth longer over 10 million rows, though a fifth less over 30 million, and `count(DISTINCT)` by a million groups takes up to 7% longer over 30 million.
- Database files and the Python package work as in 0.3.5.

## 0.3.5 · Developer preview

This release corrects wrong answers. Update if you use window frames that go back or forward by months.

- A frame such as `RANGE BETWEEN INTERVAL 1 MONTH PRECEDING AND CURRENT ROW` could miss rows where the rows of a partition, or all rows without `PARTITION BY`, do not fit in the memory limit. Sums and counts were then too low. It needs a month that is shorter than the one before or after it: a month before March 29 and a month before March 30 are both February 29. Earlier versions, 0.3.4 among them, have this error. Frames by days over `TIMESTAMP WITH TIME ZONE` could miss rows in the same way where clocks change.
- Nothing else changes. Database files and the Python package work as in 0.3.4.

## 0.3.4 · Developer preview

- Writing Parquet takes less than half the time with Zstandard and about a quarter with Snappy, the default. Numbers and texts are packed by code that knows where each value begins. The files are standard: DuckDB, Polars and PyArrow read them as before. Snappy files are about 3% larger than in 0.3.3, Zstandard files 9% smaller.
- Writing CSV takes about a third less time: digits are written eight at a time, and the file is written while its next rows are made.
- Reading plain CSV is up to nine times as fast and takes tens of MB at most in our tests, instead of hundreds. Values are found 64 bytes at a time, and only the columns that a query asks for are read. Small files start sooner as well. Gzipped CSV is read in a third of the time, but is still unpacked in memory as a whole: allow about twice its unpacked size.
- Plain CSV files over 4 GB can be read. Errors in files with Windows line endings name the right line. Where a file has several bad values, another one may be reported first than in 0.3.3.
- `median` and quantiles over all rows look only at values near the middle. Sums, filters and `ORDER BY ... LIMIT` over floats read the column where it lies.
- `count(DISTINCT)` of short texts and of nearly unique values, `INTERSECT` and `EXCEPT` of many rows, sorting by short texts, `gcd`, `lcm`, `jaccard`, `bit_and`, `bit_or`, `bit_xor` and `bit_count` take less time.
- Database files and the Python package work as in 0.3.3.

## 0.3.3 · Developer preview

- Window top-k filtering (`row_number() <= k` and `rank() <= k` over `PARTITION BY ... ORDER BY ...`) now periodically drops gathered rows beaten by later batches, keeping memory bounded (~100 MB at 1 billion rows under a 512 MB limit instead of running out of memory on time-ordered data).
- Ungrouped `count(DISTINCT)` adds per-worker dense bitsets for narrow signed integer/date/timestamp/decimal ranges, flat open-addressed 64-bit sets for sparse numbers and floats, and inline short-string (0–7 byte) + tagged long-string sets for text, with automatic spill to shared piles at high cardinality and reduced re-thinning on unique streams.
- Database files and the Python package work as in 0.3.2.

## 0.3.2 · Developer preview

- Monodons is built with Blood 0.0.28, and its source also compiles with 0.0.26. The source of 0.3.1 does not compile with 0.0.28.
- Parquet cardinality estimation now bounds dictionary-encoded columns from their per-row byte width and avoids `1 / rows` guesses on equality filters when distinct counts are absent, preventing fact-table hash builds in multi-table joins.
- Direct-indexed grouping scales up to larger integer key spaces (including multi-key `GROUP BY`) and merges per-thread tables by key range without hashing when memory allows.
- Join ordering and execution fixes: inequality join conditions (`>=`, `BETWEEN`) push min/max bounds down to narrow the other side; join inputs waiting on a future equality key stay behind inputs that unlock it; wide dictionary-coded strings are sized by code width rather than expanded per chunk.
- Database files and the Python package work as in 0.3.1.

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
