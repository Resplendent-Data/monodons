"""Stands in for DuckDB, so that code written for it runs on Monodons. Put this folder's parent first on the path."""

import sys

import monodons
from monodons import *  # noqa: F403
from monodons import _errors, _types

globals().update({name: getattr(monodons, name) for name in dir(monodons) if not name.startswith("__")})
globals().update({name: getattr(_errors, name) for name in _errors.NAMES})
__version__ = monodons.duckdb_version


class _SqlTypes(type(sys)):
    DuckDBPyType = _types.DuckDBPyType


sqltypes = _SqlTypes("duckdb.sqltypes")
_TYPES = {name: name for name in ("BIGINT", "BIT", "BLOB", "BOOLEAN", "DATE", "DOUBLE", "FLOAT", "HUGEINT", "INTEGER", "INTERVAL", "SMALLINT", "TIME", "TIMESTAMP", "TIMESTAMP_MS", "TIMESTAMP_NS", "TIMESTAMP_S", "TIME_NS", "TINYINT", "UBIGINT", "UHUGEINT", "UINTEGER", "USMALLINT", "UTINYINT", "UUID", "VARCHAR", "VARIANT")}
_TYPES |= {"SQLNULL": '"NULL"', "TIMESTAMP_TZ": "TIMESTAMP WITH TIME ZONE", "TIME_TZ": "TIME WITH TIME ZONE"}
for _name, _text in _TYPES.items():
    setattr(sqltypes, _name, _types.DuckDBPyType(_text))
sqltypes.__all__ = [*_TYPES, "DuckDBPyType"]
sys.modules["duckdb.sqltypes"] = sqltypes
sys.modules["duckdb.typing"] = sqltypes
