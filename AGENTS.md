# Working on Monodons

This file is for work on the engine. To use Monodons in another project, read `skills/monodons/SKILL.md` instead.

Read `README.md` first. Build from the repository root with Blood 0.0.26. Use a separate Python 3.12+ virtual environment. Keep `python/shim` off `PYTHONPATH` during development, so that `import duckdb` is DuckDB.

- Python build: `blood pkg fetch` then `sh tools/py.sh`. The loader looks beside the installed module, then under `build/`.
- Smoke test: `.venv/bin/python tools/preview.py`. For an installed wheel use `.venv/bin/python -I tests/preview.py` instead.
- Differential tests: install the pinned comparison packages from `README.md`, then run `.venv/bin/python tools/preview.py --full`. Check the entire output for refusals and known differences.
- Skill: `PYTHONPATH=python .venv/bin/python tests/skill.py` runs the samples in `skills/monodons/SKILL.md` and checks what it says fails. Change the skill together with the behavior.
- Blood example: `blood build monodons_demo.main -o build/monodons-demo`. Run it and expect 0, 1 and 2 on separate lines.
- The SQL path runs through `src/lexer.blood`, `parser.blood`, `bind.blood`, `opt.blood`, `lower.blood`, then `exec.blood`. Connection state lives in `src/session.blood`. See `src/cabi.blood` and `python/monodons/_lib.py` for the Python boundary.
- `src/main.blood` builds a test harness, `monodons batch|plan`, which runs or explains the queries of a case file. It is no command line client.
- `src/accents.blood`, `arity.blood`, `listing.blood`, `marks.blood` and `sigs.blood` are generated: change `tools/accents.py` and its neighbours, run them with DuckDB 2.0.1 on Python 3.14+, and commit both.
- Use synthetic reproductions and trusted inputs. Do not commit local databases, credentials, private SQL, test outputs or build artifacts. Keep diagnostics free of private data.
- Preserve database compatibility. Check results before performance. A returned Arrow buffer must contain only result rows, including any unused bytes and values under NULLs.
