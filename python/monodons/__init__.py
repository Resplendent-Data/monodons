"""Monodons: an analytical SQL engine over Parquet, with the interface of DuckDB's Python client."""

from monodons import _errors, _lib
from monodons._connection import (
    DuckDBPyConnection,
    DuckDBPyRelation,
    ExpectedResultType,
    Statement,
    StatementType,
    connect,
    extract_statements,
    token_type,
    tokenize,
)
from monodons._errors import *  # noqa: F403
from monodons._types import DuckDBPyType

__version__ = _lib.version()
#: The version of DuckDB whose SQL and interface this is; `import duckdb` by way of the stand-in says so too.
duckdb_version = "2.0.1"
_default: DuckDBPyConnection | None = None


def _shared() -> DuckDBPyConnection:
    global _default
    if _default is None:
        _default = connect()
    return _default


def execute(query: object, parameters: object = None) -> DuckDBPyConnection:
    return _shared().execute(query, parameters)


def sql(query: object, *, alias: str = "", params: object = None) -> DuckDBPyRelation | None:
    return _shared().sql(query, alias=alias, params=params)


query = sql
globals().update({name: getattr(_errors, name) for name in _errors.NAMES})
