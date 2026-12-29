"""Connections and relations with the interface of DuckDB's Python client."""

from __future__ import annotations

import contextlib
import copy
import ctypes
import datetime as dt
import enum
import functools
import itertools
import math
import os
import re
import threading
import time
import uuid
import weakref
from collections import deque
from collections.abc import Callable, Iterator, Mapping, Sequence
from types import TracebackType
from typing import Any
from zoneinfo import ZoneInfo

import pyarrow as pa
import pyarrow.compute as pc

from monodons import _lib
from monodons._errors import BinderException, CatalogException, ConnectionException, DatabaseError, InternalException, InterruptException, InvalidInputException, NotImplementedException, ParserException, ResourceInUseException
from monodons._types import DuckDBPyType, literal


class StatementType(enum.Enum):
    INVALID = 0
    SELECT = 1
    INSERT = 2
    UPDATE = 3
    CREATE = 4
    DELETE = 5
    PREPARE = 6
    EXECUTE = 7
    ALTER = 8
    TRANSACTION = 9
    COPY = 10
    EXPLAIN = 14
    DROP = 15
    EXPORT = 16
    PRAGMA = 17
    VACUUM = 18
    CALL = 19
    SET = 20
    LOAD = 21
    ATTACH = 25
    DETACH = 26
    MERGE_INTO = 30


class ExpectedResultType(enum.Enum):
    QUERY_RESULT = 0
    CHANGED_ROWS = 1
    NOTHING = 2


_UNFINISHED = (
    "Resource In Use Error: connection has an unfinished result from execute(); call complete() or abort(), or fetch until a fetch returns no rows, "
    "before other work on this connection, or use a separate connection from cursor()"
)
_SELECT = re.compile(r"select\b", re.IGNORECASE)
# How many bytes of unread rows wait in memory while the connection does something else. DuckDB refuses to do anything else then.
_KEPT = 268435456


class token_type(enum.Enum):  # noqa: N801
    identifier = 0
    numeric_const = 1
    string_const = 2
    operator = 3
    keyword = 4
    comment = 5


_ROWS = (ExpectedResultType.QUERY_RESULT,)
_CHANGED = (ExpectedResultType.CHANGED_ROWS, ExpectedResultType.QUERY_RESULT)
_EXPECTED = {
    StatementType.SELECT: _ROWS,
    StatementType.EXPLAIN: _ROWS,
    StatementType.CALL: _ROWS,
    StatementType.PRAGMA: _ROWS,
    StatementType.INSERT: _CHANGED,
    StatementType.UPDATE: _CHANGED,
    StatementType.DELETE: _CHANGED,
    StatementType.COPY: _CHANGED,
    StatementType.CREATE: (*_CHANGED, ExpectedResultType.NOTHING),
    StatementType.EXECUTE: (*_CHANGED, ExpectedResultType.NOTHING),
    StatementType.MERGE_INTO: (*_CHANGED, ExpectedResultType.NOTHING),
}


class Statement:
    """One statement of a script: its kind, text and parameter names."""

    def __init__(self, kind: str, query: str, names: list[str]) -> None:
        self.type = StatementType[kind]
        self.query = query
        self.named_parameters = set(names)
        self.expected_result_type = list(_EXPECTED.get(self.type, (ExpectedResultType.NOTHING,)))


def _is_empty(query: str) -> bool:
    """Whether there is nothing in it to run, but for semicolons and comments."""
    rest = query.lstrip(" \t\r\n;")
    return not rest or (rest.startswith(("--", "/*")) and not extract_statements(query))


def extract_statements(query: str, errors_as_json: bool = False) -> list[Statement]:
    _lib.call("statements", query, int(errors_as_json))
    raw = query.encode("utf-8", "surrogatepass")
    out = []
    for row in _lib.text().split("\x1e")[:-1]:
        kind, start, end, *names = row.split("\x1f")
        out.append(Statement(kind, raw[int(start) : int(end)].decode("utf-8", "surrogatepass"), names))
    return out


def tokenize(query: str) -> list[tuple[int, token_type]]:
    """Token starts are byte offsets, as DuckDB reports them."""
    _lib.call("tokens", query)
    flat = _lib.text().split()
    return [
        (int(at), token_type.__members__.get(kind, token_type.operator))
        for at, kind in zip(flat[::2], flat[1::2], strict=True)
    ]


def _local_zone() -> str:
    zone = os.environ.get("TZ", "").lstrip(":")
    if not zone:
        zone = os.path.realpath("/etc/localtime").partition("zoneinfo/")[2]
    try:
        return ZoneInfo(zone).key if zone else "UTC"
    except Exception:
        return "UTC"


# ---------------------------------------------------------------- values


def _plain(kind: DuckDBPyType) -> Callable[[Any], Any] | None:
    """How a value pyarrow made becomes the one DuckDB would, or None when it is the same."""
    name = kind.id
    if name == "hugeint":
        return int
    if name == "uhugeint":
        return lambda v: int(v) % 2**128
    if name == "uuid":
        return uuid.UUID
    if name == "bit":
        # The first byte says how many of the highest bits do not count.
        return lambda v: "".join(f"{byte:08b}" for byte in v[1:])[v[0] :]
    if name == "time with time zone":
        return _zoned_time
    if name == "interval":
        return lambda v: dt.timedelta(days=v.months * 30 + v.days, microseconds=v.nanoseconds // 1000)
    if name == "timestamp with time zone":
        return lambda v: v.astimezone(ZoneInfo(str(v.tzinfo))) if not isinstance(v, str) and v.tzinfo is not None and not isinstance(v.tzinfo, ZoneInfo) else v
    if name == "list":
        inner = _plain(kind.children[0][1])  # type: ignore[arg-type]
        return None if inner is None else lambda v: [None if x is None else inner(x) for x in v]
    if name == "array":
        inner = _plain(kind.children[0][1])  # type: ignore[arg-type]
        return tuple if inner is None else lambda v: tuple(None if x is None else inner(x) for x in v)
    if name == "map":
        (_, key), (_, value) = kind.children
        of_key, of_value = _plain(key) or (lambda x: x), _plain(value) or (lambda x: x)  # type: ignore[arg-type]
        if key.id in {"list", "array", "struct", "tuple", "map"}:  # type: ignore[union-attr]
            # No Python dictionary takes these as keys.
            return lambda v: {"key": [of_key(k) for k, _ in v], "value": [None if x is None else of_value(x) for _, x in v]}
        return lambda v: {of_key(k): None if x is None else of_value(x) for k, x in v}
    if name == "tuple":
        places = [_plain(t) for _, t in kind.children]  # type: ignore[arg-type]
        return lambda v: tuple(x if f is None or x is None else f(x) for f, x in zip(places, v.values(), strict=True))
    if name == "struct":
        parts = [(n, _plain(t)) for n, t in kind.children]  # type: ignore[arg-type]
        if all(f is None for _, f in parts):
            return None
        return lambda v: {n: v[n] if f is None or v[n] is None else f(v[n]) for n, f in parts}
    return None


def _zoned_time(number: int) -> dt.time | str:
    """A TIME WITH TIME ZONE from the number the engine keeps it as: the time in UTC over how far behind +15:59:59 the clock is."""
    behind = number & 0xFFFFFF
    micros, offset = (number >> 24) - behind * 1_000_000, 57599 - behind
    if micros == 86_400_000_000:
        size = abs(offset)
        return f"24:00:00{'-' if offset < 0 else '+'}{size // 3600:02}" + (f":{size // 60 % 60:02}" if size % 3600 else "") + (f":{size % 60:02}" if size % 60 else "")
    return (dt.datetime.min + dt.timedelta(microseconds=micros)).time().replace(tzinfo=dt.timezone(dt.timedelta(seconds=offset)))


def _on_clocks(column: pa.Array, kind: DuckDBPyType) -> pa.Array:
    """The column for Arrow, which has no times with a zone: what the clocks of those in it show."""
    if not _ZONED_TIME.search(str(kind)):
        return column
    if kind.id == "time with time zone":
        behind = pc.bit_wise_and(column, 0xFFFFFF)
        return pc.subtract(pc.shift_right(column, 24), pc.multiply(behind, 1_000_000)).cast(pa.time64("us"))
    if column.offset:
        column = column.take(pa.array(range(len(column))))
    inside = [t for _, t in kind.children if isinstance(t, DuckDBPyType)]
    own, valid = column.type, column.buffers()[:1]
    if kind.id in {"struct", "tuple"}:
        parts = [_on_clocks(column.field(at), t) for at, t in enumerate(inside)]
        return pa.Array.from_buffers(pa.struct([f.with_type(p.type) for f, p in zip(own, parts, strict=True)]), len(column), valid, column.null_count, 0, parts)
    if kind.id == "map":
        keys, items = _on_clocks(column.keys, inside[0]), _on_clocks(column.items, inside[1])
        made = pa.map_(own.key_field.with_type(keys.type), own.item_field.with_type(items.type))
        pairs = pa.StructArray.from_arrays([keys, items], fields=[made.key_field, made.item_field])
        return pa.Array.from_buffers(made, len(column), column.buffers()[:2], column.null_count, 0, [pairs])
    items = _on_clocks(column.values, inside[0])
    field = own.value_field.with_type(items.type)
    if kind.id == "array":
        return pa.Array.from_buffers(pa.list_(field, own.list_size), len(column), valid, column.null_count, 0, [items])
    return pa.Array.from_buffers(pa.list_(field), len(column), column.buffers()[:2], column.null_count, 0, [items])


_ZONED_TIME = re.compile(r"\bTIME WITH TIME ZONE")
_NOT_IN_ARROW = re.compile(r"\b(U?HUGEINT|BIT|UUID|JSON|ENUM|TIME WITH TIME ZONE)\b")


def _huge(column: pa.Array, signed: bool = True) -> list[int | None]:
    """128-bit integers from their bytes: pyarrow keeps only 38 of the 39 digits they can have."""
    raw = column.buffers()[1]
    if raw is None:
        return [None] * len(column)
    data, start = memoryview(raw), column.offset
    valid = column.is_valid().to_pylist()
    return [
        int.from_bytes(data[16 * at : 16 * at + 16], "little", signed=signed) if ok else None
        for at, ok in enumerate(valid, start=start)
    ]


def _in_micros(kind: pa.DataType) -> pa.DataType:
    """The type with microseconds for nanoseconds, which is what Python's own types hold."""
    if pa.types.is_timestamp(kind):
        return pa.timestamp("us", kind.tz)
    if pa.types.is_time64(kind):
        return pa.time64("us")
    if pa.types.is_map(kind):
        return pa.map_(_in_micros(kind.key_type), _in_micros(kind.item_type))
    if pa.types.is_list(kind):
        return pa.list_(kind.value_field.with_type(_in_micros(kind.value_type)))
    if pa.types.is_fixed_size_list(kind):
        return pa.list_(kind.value_field.with_type(_in_micros(kind.value_type)), kind.list_size)
    if pa.types.is_struct(kind):
        return pa.struct([field.with_type(_in_micros(field.type)) for field in kind])
    return kind


def _day_text(days: int) -> str:
    """A date Python has no value for, as days since 1970."""
    days += 719468
    era, day = divmod(days, 146097)
    year = (day - day // 1460 + day // 36524 - day // 146096) // 365
    day -= 365 * year + year // 4 - year // 100
    month = (5 * day + 2) // 153
    day -= (153 * month + 2) // 5 - 1
    month += 3 if month < 10 else -9
    year += era * 400 + (month <= 2)
    return f"{year if year > 0 else 1 - year:04}-{month:02}-{day:02}{'' if year > 0 else ' (BC)'}"


_FAR_DATE, _FAR_TIME, _EPOCH = 2**31 - 1, 2**63 - 1, dt.datetime(1970, 1, 1)


def _day(days: int) -> dt.date | str:
    if abs(days) == _FAR_DATE:
        return dt.date.max if days > 0 else dt.date.min
    return dt.date.fromordinal(days + 719163) if -719162 <= days <= 2932896 else _day_text(days)


def _moment(micros: int, zone: str | None) -> dt.datetime | str:
    if abs(micros) == _FAR_TIME:
        return dt.datetime.max if micros > 0 else dt.datetime.min
    days, rest = divmod(micros, 86_400_000_000)
    if -719162 <= days <= 2932896:
        value = _EPOCH + dt.timedelta(microseconds=micros)
        if zone is None:
            return value
        try:
            return value.replace(tzinfo=dt.timezone.utc).astimezone(ZoneInfo(zone))
        except OverflowError:
            pass  # the clocks there show a year Python does not have
    seconds, part = divmod(rest, 1_000_000)
    text = f"{_day_text(days)} {seconds // 3600:02}:{seconds // 60 % 60:02}:{seconds % 60:02}"
    return text + (f".{part:06}".rstrip("0") if part else "") + ("+00" if zone else "")


def _each(make: Callable[[Any], Any], column: pa.Array, nulls: int) -> list[Any]:
    values = column.to_pylist()
    return [None if v is None else make(v) for v in values] if nulls else list(map(make, values))


def _odd(column: pa.Array) -> bool:
    """Whether there is an infinite timestamp or a time of 24:00:00 in it, which pyarrow would take for another one."""
    kind = column.type
    if pa.types.is_timestamp(kind):
        ends = pc.min_max(column.cast(pa.int64())).as_py()
        return ends["max"] == _FAR_TIME or ends["min"] == -_FAR_TIME
    if pa.types.is_time64(kind):
        return bool(pc.max(column.cast(pa.int64())).as_py() == (86_400_000_000 if kind.unit == "us" else 86_400_000_000_000))
    if pa.types.is_map(kind):
        return _odd(column.keys) or _odd(column.items)
    if pa.types.is_list(kind) or pa.types.is_fixed_size_list(kind):
        return _odd(column.values)
    return pa.types.is_struct(kind) and any(_odd(part) for part in column.flatten())


def _values(column: pa.Array) -> list[Any]:
    """The column's values for Python. Dates outside its years 1 to 9999 are text, and infinite ones the last it has."""
    kind = column.type
    if pa.types.is_dictionary(kind):
        return column.dictionary_decode().to_pylist()
    try:
        if (pa.types.is_nested(kind) or pa.types.is_time64(kind)) and _odd(column) or kind == pa.timestamp("ns", getattr(kind, "tz", None)):
            raise ValueError
        # Python makes these from text and day numbers several times faster than pyarrow does one by one.
        if pa.types.is_date32(kind):
            return _each(dt.date.fromordinal, pc.add(column.cast(pa.int32()), 719163), column.null_count)
        if pa.types.is_timestamp(kind) and kind.tz is None and kind.unit == "us":
            return _each(dt.datetime.fromisoformat, column.cast(pa.string()), column.null_count)
        return column.to_pylist()
    except (OverflowError, ValueError):
        pass
    valid = column.is_valid().to_pylist()
    if pa.types.is_date32(kind):
        return [None if v is None else _day(v) for v in column.cast(pa.int32()).to_pylist()]
    if pa.types.is_time64(kind):
        micros = column.cast(pa.time64("us"), safe=False)
        return ["24:00:00" if at == 86_400_000_000 else v for at, v in zip(micros.cast(pa.int64()).to_pylist(), micros.to_pylist(), strict=True)]
    if pa.types.is_timestamp(kind):
        plain = column.cast(pa.timestamp("us", kind.tz), safe=False).cast(pa.int64()).to_pylist()
        # The infinities are the largest numbers there are, in every unit.
        far = [v if v is not None and abs(v) == _FAR_TIME else None for v in column.cast(pa.int64()).to_pylist()]
        return [None if v is None else _moment(end or v, kind.tz) for v, end in zip(plain, far, strict=True)]
    if pa.types.is_map(kind):
        ends = column.offsets.to_pylist()
        first, size = ends[0], ends[-1] - ends[0]
        keys, items = _values(column.keys.slice(first, size)), _values(column.items.slice(first, size))
        return [list(zip(keys[a - first : b - first], items[a - first : b - first], strict=True)) if ok else None for a, b, ok in zip(ends, ends[1:], valid)]
    if pa.types.is_list(kind) or pa.types.is_large_list(kind):
        ends = column.offsets.to_pylist()
        items = _values(column.values.slice(ends[0], ends[-1] - ends[0]))
        return [items[a - ends[0] : b - ends[0]] if ok else None for a, b, ok in zip(ends, ends[1:], valid)]
    if pa.types.is_fixed_size_list(kind):
        size = kind.list_size
        items = _values(column.values.slice(column.offset * size, len(column) * size))
        return [items[at * size : at * size + size] if ok else None for at, ok in enumerate(valid)]
    if pa.types.is_struct(kind):
        parts = [_values(part) for part in column.flatten()]
        names = [kind.field(at).name for at in range(kind.num_fields)]
        return [dict(zip(names, row, strict=True)) if ok else None for ok, *row in zip(valid, *parts, strict=True)]
    return [_values(column.slice(at, 1))[0] if len(column) > 1 else column[0].as_py() for at in range(len(column))]


def _rows(batch: pa.RecordBatch, types: list[DuckDBPyType]) -> list[tuple[Any, ...]]:
    columns = []
    for column, kind in zip(batch.columns, types, strict=True):
        if kind.id in {"hugeint", "uhugeint"}:
            columns.append(_huge(column, kind.id == "hugeint"))
            continue
        if "_NS" in str(kind) and not _odd(column):
            column = column.cast(_in_micros(column.type), safe=False)
        values = _values(column)
        change = _plain(kind)
        if change is not None:
            values = [None if v is None else change(v) for v in values]
        columns.append(values)
    return list(zip(*columns, strict=True))


# A row takes far more memory as a tuple, so those of a batch are made a few at a time when they are read that way.
_AT_ONCE = 2048


class _Lock:
    """A lock its thread can take again, which knows how often it did, and whether whoever has it was told to stop since."""

    def __init__(self) -> None:
        self._lock = threading.RLock()
        self._depth = 0
        self.told = False

    def __enter__(self) -> None:
        self._lock.acquire()
        self._depth += 1
        if self._depth == 1:
            self.told = False

    def __exit__(self, *_: object) -> None:
        self._depth -= 1
        self._lock.release()

    def within(self, seconds: float) -> bool:
        """Take it if nobody else has it, or lets go of it before long."""
        if not self._lock.acquire(timeout=seconds):
            return False
        self._depth += 1
        return True

    def idle(self) -> bool:
        """Take it if nobody has it, not even this thread."""
        if not self._lock.acquire(blocking=False):
            return False
        if self._depth:
            self._lock.release()
            return False
        self._depth = 1
        return True


@functools.lru_cache(256)
def _short_type(text: str) -> DuckDBPyType:
    return DuckDBPyType(_lib.unsealed(text))


def _type(text: str) -> DuckDBPyType:
    """The type the engine wrote as ``text``. The same few come again and again; an ENUM can be megabytes long."""
    return _short_type(text) if len(text) < 64 else DuckDBPyType(_lib.unsealed(text))


class _Pieces:
    """What a reader reads, ``size`` rows at a time or, with 0, as they come. Several threads may ask for the next ones. ``owner``
    stays until all are read. An error comes again each time, for an end after it would say that these were all rows."""

    def __init__(self, result: _Result, size: int, owner: object) -> None:
        self.result: _Result | None = result
        self.size, self.owner = size, owner
        self.busy = result.connection._lock
        # The batch at hand, and where its next piece begins. Nobody waits for anything while holding `place`: a statement that
        # has the connection may read this very reader, while another thread that reads it waits for the connection.
        self.batch: pa.RecordBatch | None = None
        self.at = 0
        self.place = threading.Lock()
        self.fault: BaseException | None = None

    def __iter__(self) -> _Pieces:
        return self

    def piece(self) -> pa.RecordBatch | None:
        with self.place:
            batch, at = self.batch, self.at
            if batch is None:
                return None
            self.at = at + self.size if self.size > 0 else batch.num_rows
            if self.at >= batch.num_rows:
                self.batch = None
            return batch.slice(at, self.size) if self.size > 0 else batch

    def __next__(self) -> pa.RecordBatch:
        while (piece := self.piece()) is None:
            with self.busy:
                if self.batch is not None:
                    continue  # which another thread has got meanwhile
                if self.fault is not None:
                    raise self.fault.with_traceback(None)
                if self.result is None:
                    raise StopIteration
                try:
                    batch = self.result.piece()
                    if batch is not None:
                        batch = self.result.on_clocks(batch)
                except BaseException as e:
                    self.fault, self.result, self.owner = e, None, None
                    raise
                if batch is None:
                    self.result = self.owner = None
                elif batch.num_rows or self.size <= 0:
                    with self.place:
                        self.batch, self.at = batch, 0
        return piece


def _all_or_error(take: Callable[..., Any]) -> Callable[..., Any]:
    """Rows are lost where taking them fails half way: a value Python has none for, an interrupt. Nobody gets those behind them."""

    @functools.wraps(take)
    def taken(self: _Result, *args: Any) -> Any:
        try:
            return take(self, *args)
        except BaseException as e:
            with self.connection._lock:
                self.ready, self.at, self.source = [], 0, None
                self.waiting.clear()
                self.end(e)
            raise

    return taken


class _Result:
    """Rows of a statement the engine is still giving out."""

    def __init__(self, connection: DuckDBPyConnection) -> None:
        self.connection = connection
        # The engine says 2 of a statement that has no rows to give, such as SET.
        self.empty = _lib.call("columns", connection._handle) == 2
        self.kind, *flat = _lib.text().split("\x1f")
        # What gives the columns their COLLATE again once they were in Arrow, if one has any.
        self.collated = _lib.unsealed(flat.pop()) if len(flat) % 2 else ""
        self.columns = [_lib.unsealed(part) for part in flat[::2]]
        self.types = [_type(part) for part in flat[1::2]]
        self.turn = connection._turn
        # The connection's lock without the count `_Lock` keeps, for what is done once for each row.
        self.lock = connection._lock._lock
        # Rows made of `source` and not all given out, the batches after it that the engine has given already, and the error
        # that comes after them.
        self.ready: list[tuple[Any, ...]] = []
        self.at = 0
        self.source: pa.RecordBatch | None = None
        self.waiting: deque[pa.RecordBatch] = deque()
        # How many rows the engine gave, and how many of them somebody took.
        self.came = self.went = 0
        self.fault: DatabaseError | None = None
        self.over = self.empty
        self.every = False
        # Whether texts are to come as views, which only Polars gets.
        self.views = False
        # Prepared for a relation whose rows nobody has asked for.
        self.idle = False
        # Somebody has taken all of its rows; DuckDB has no Arrow data of it after that.
        self.gone = False
        self.rowcount = -1

    @functools.cached_property
    def schema(self) -> pa.Schema:
        if self.empty:
            # By the time somebody asks, the engine may be at another statement.
            return pa.schema([(name, pa.int64() if name == "Count" else pa.bool_()) for name in self.columns])
        return _lib.read_schema(self.connection._handle, self.views)

    @functools.cached_property
    def zoned(self) -> bool:
        return any(_ZONED_TIME.search(str(t)) for t in self.types)

    @functools.cached_property
    def shown(self) -> pa.Schema:
        """The schema as others than this module may see it."""
        return self.on_clocks(pa.RecordBatch.from_arrays([pa.array([], f.type) for f in self.schema], schema=self.schema)).schema

    def check_turn(self) -> None:
        self.connection._check()
        if self.turn != self.connection._turn:
            raise InvalidInputException("Invalid Input Error: Attempting to fetch from an unsuccessful or closed streaming query result")

    def batch(self) -> pa.RecordBatch | None:
        """The next batch from the engine."""
        if self.over:
            self.check_fault()
            return None
        with self.connection._lock:
            self.check_turn()
            schema = self.schema
            try:
                batch = _lib.read_batch(self.connection._handle, schema, self.every)
            except BaseException as e:
                self.end(e)
                raise
        if batch is None:
            self.over = True
        else:
            self.came += batch.num_rows
        return batch

    def check_fault(self) -> None:
        """An error comes again each time, for an end after it would say that these were all rows."""
        if self.fault is not None:
            raise self.fault.with_traceback(None)

    def end(self, error: BaseException) -> None:
        """Nothing comes from the engine any more but this error."""
        with self.connection._lock:
            if not isinstance(error, DatabaseError):
                if not self.over and self.turn == self.connection._turn:
                    with contextlib.suppress(DatabaseError):
                        _lib.call("finish", self.connection._handle)
                error = InvalidInputException(f"Invalid Input Error: {type(error).__name__}: {error}")
            # The one that is raised knows its frames, and they have all rows taken so far.
            self.over, self.fault = True, copy.copy(error)

    def next(self) -> pa.RecordBatch | None:
        """The next batch nobody has seen."""
        with self.connection._lock:
            return self.waiting.popleft() if self.waiting else self.batch()

    def keep(self, most: float = math.inf) -> bool:
        """Take all rows at once, so that the connection is free. An error waits for whoever reads up to it. Says whether all
        that waits here now is no more than ``most`` bytes; if it is, some are left."""
        self.every = most == math.inf
        size = sum(batch.nbytes for batch in self.waiting) if most < math.inf else 0
        try:
            while not self.over:
                if size > most:
                    return False
                batch = self.batch()
                if batch is not None and batch.num_rows:
                    self.waiting.append(batch)
                    size += batch.nbytes
        except DatabaseError as e:
            self.end(e)
        return True

    def finish(self) -> None:
        """Run it to its end now."""
        self.keep()
        self.check_fault()

    def start(self) -> None:
        """Run it up to its first rows."""
        self.unread()
        self.check_fault()

    def unread(self) -> bool:
        """Whether the engine still has something to give."""
        try:
            while not self.over and self.at >= len(self.ready) and not self.waiting:
                batch = self.batch()
                if batch is not None and batch.num_rows:
                    self.waiting.append(batch)
        except DatabaseError as e:
            self.end(e)
        return not self.over

    def stop(self) -> None:
        self.ready, self.at, self.source, self.fault = [], 0, None, None
        self.waiting.clear()
        self.came = self.went = 0
        if not self.over and self.turn == self.connection._turn:
            _lib.call("finish", self.connection._handle)
        self.over = True

    def cut(self) -> None:
        """Stop it for another statement, and tell so whoever reads on."""
        self.stop()
        self.over, self.turn = False, -1

    def moved(self) -> _Result:
        """The same result for another reader; this one is at its end."""
        other = copy.copy(self)
        self.gone = True
        self.ready, self.at, self.source, self.fault, self.waiting, self.over = [], 0, None, None, deque(), True
        self.came = self.went = 0
        return other

    def piece(self) -> pa.RecordBatch | None:
        """The next rows as they came, those first that are left of a batch somebody has begun to read, or None at the end."""
        with self.connection._lock:
            if self.source is not None and self.at < len(self.ready):
                batch: pa.RecordBatch | None = self.source.slice(self.at)
            else:
                batch = self.next()
            self.used(0 if batch is None else batch.num_rows, batch is None)
            return batch

    def batches(self) -> Iterator[pa.RecordBatch]:
        # Others may call `keep` between two batches.
        while (batch := self.piece()) is not None:
            yield batch

    def used(self, more: int, end: bool) -> None:
        """Let go of the rows that were made into tuples, of which somebody has those before ``at``, and gets ``more`` others now.
        At the end every row has to be gone."""
        self.went += self.at + more
        self.ready, self.at, self.source = [], 0, None
        if end and self.came != self.went:
            raise InternalException(f"INTERNAL Error: rows do not balance in the answer: {self.came} in, {self.went} out")

    def make(self, most: int | None) -> pa.RecordBatch | None:
        """The next rows to become tuples, no more than ``most`` at once, or None at the end."""
        batch = None
        while batch is None or not batch.num_rows:
            batch = self.next()
            if batch is None:
                return None
        if most is not None and batch.num_rows > most:
            self.waiting.appendleft(batch.slice(most))
            batch = batch.slice(0, most)
        return batch

    def some(self, count: int | None) -> list[tuple[Any, ...]]:
        """The next rows, no more than ``count`` and all from one batch, or none at the end. Other threads may read the same
        result: they must not look for a batch while this one makes rows of it, or they would take that for the end."""
        with self.lock:
            if self.at >= len(self.ready):
                batch = self.make(None if count is None else max(_AT_ONCE, count))
                self.used(0, batch is None)
                if batch is None:
                    return []
                rows = _rows(batch, self.types)
                if count is None or len(rows) <= count:
                    self.went += len(rows)
                    return rows
                self.ready, self.source = rows, batch
            out = self.ready[self.at :] if count is None else self.ready[self.at : self.at + count]
            self.at += len(out)
            return out

    @_all_or_error
    def fetch(self, count: int | None) -> list[tuple[Any, ...]]:
        out: list[tuple[Any, ...]] = []
        while count is None or len(out) < count:
            rows = self.some(None if count is None else count - len(out))
            if not rows:
                break
            if out:
                out.extend(rows)
            else:
                out = rows
        return out

    def one(self) -> tuple[Any, ...] | None:
        with self.lock:
            if self.at < len(self.ready):
                self.at += 1
                return self.ready[self.at - 1]
        rows = self.fetch(1)
        return rows[0] if rows else None

    def rows(self) -> Iterator[tuple[Any, ...]]:
        while rows := self.fetch(_AT_ONCE):
            yield from rows

    def on_clocks(self, batch: pa.RecordBatch) -> pa.RecordBatch:
        """The batch as others than this module may see it."""
        if not self.zoned:
            return batch
        columns = [_on_clocks(c, t) for c, t in zip(batch.columns, self.types, strict=True)]
        return pa.RecordBatch.from_arrays(columns, schema=pa.schema([f.with_type(c.type) for f, c in zip(batch.schema, columns, strict=True)]))

    def reader(self, size: int = 0, owner: object = None) -> pa.RecordBatchReader:
        """Reads the rows in batches, and keeps ``owner`` until they are read."""
        with self.connection._lock:
            schema = self.shown
            if not self.over:
                self.connection._reading, self.connection._streams = weakref.ref(self), True
        return pa.RecordBatchReader.from_batches(schema, _Pieces(self, size, owner))

    def table(self) -> pa.Table:
        whole = self.whole()
        return pa.Table.from_batches(map(self.on_clocks, whole.to_batches()), self.shown) if self.zoned else whole

    @_all_or_error
    def whole(self) -> pa.Table:
        """All rows, as the engine gives them."""
        self.every = True
        with self.connection._lock:
            schema = self.schema
        parts = [pa.Table.from_batches(list(self.first()), schema)]
        while True:
            with self.connection._lock:
                if self.over or self.waiting or self.at < len(self.ready):
                    # The end, or what another thread has begun to read meanwhile.
                    batch = self.piece()
                    if batch is None:
                        break
                    rows = pa.Table.from_batches([batch], schema)
                else:
                    self.check_turn()
                    rows, self.over = _lib.read_many(self.connection._handle, schema)
                    self.came += rows.num_rows
                    self.went += rows.num_rows
            parts.append(rows)
        return pa.concat_tables(parts) if len(parts) > 1 else parts[0]

    def polars(self) -> Any:
        """All rows as a frame. Polars would write every text once more if it did not come as a view."""
        import polars as pl

        self.views = True
        return pl.from_arrow(self.table())

    def first(self) -> Iterator[pa.RecordBatch]:
        """The rows that are here already, or the first ones, and all of them if an error comes after them."""
        for batch in self.batches():
            yield batch
            if not self.waiting and self.fault is None:
                return


def _pandas(table: pa.Table) -> Any:
    # Each column's Arrow memory goes as soon as pandas has its own. Nobody else has the table.
    return table.to_pandas(split_blocks=True, self_destruct=True)


class DuckDBPyConnection:
    """One connection. Its calls take turns; ``interrupt`` works from any thread."""

    def __init__(self, handle: int) -> None:
        self._handle = handle
        self._session = _lib.lib.monodons_session(handle)
        self._lock = _Lock()
        self._gate = threading.Lock()
        self._turn = 0
        self._cursors: weakref.WeakSet[DuckDBPyConnection] = weakref.WeakSet()
        self._names = itertools.count()
        self._result: _Result | None = None
        # What the engine is giving out, whether an Arrow reader hands it on, and the names of data that can go once nothing is
        # read any more.
        self._reading: weakref.ref[_Result] | None = None
        self._streams = False
        self._stale: list[str] = []
        self._registered: set[str] = set()
        self._profiling = False
        self._json_errors = False
        self._file: _File | None = None

    def _check(self) -> None:
        if not self._handle:
            raise ConnectionException("Connection Error: Connection already closed!")

    # -- running

    def _settle(self, *, refuse: bool = False) -> None:
        """Make way for other work. Rows nobody has fetched yet are kept, or, where DuckDB does so, stop it. A reader ends."""
        reading = self._reading() if self._reading is not None else None
        if reading is None or reading.over:
            return
        if reading.idle:
            reading.stop()
            return
        if self._streams:
            # DuckDB goes on once a reader is closed, and refuses before. PyArrow has nothing that tells us which it is.
            reading.cut()
            self._reading = None
            return
        if refuse and reading is self._result and reading.unread():
            raise ResourceInUseException(_UNFINISHED)
        if not reading.keep(_KEPT):
            raise ResourceInUseException(_UNFINISHED)
        if isinstance(reading.fault, InterruptException):
            # Whoever interrupts means what the connection is doing now, not only the rows it had to fetch first.
            raise reading.fault

    def _run(self, query: str, parameters: object = None) -> _Result:
        """Run a statement beside the last result of ``execute``, which has to be settled."""
        with self._lock:
            self._check()
            self._turn += 1
            self._clear()
            try:
                arguments = _arguments(query, parameters)
            except (InvalidInputException, NotImplementedException, ParserException, BinderException) as error:
                # What fails before it runs undoes an open transaction all the same, but for values that Python cannot hand over.
                if "Unable to transform" not in str(error) and "can only be passed as" not in str(error):
                    self._spoil()
                raise
            with self._gate:
                # Making way for the statement may have taken a while, and whoever interrupted that meant the statement too.
                if self._lock.told:
                    raise InterruptException("INTERRUPT Error: Interrupted!")
                _lib.lib.monodons_begin(self._session)
            _lib.call("run", self._handle, query, arguments)
            result = _Result(self)
            self._reading, self._streams = weakref.ref(result), False
            return result

    def _spoil(self) -> None:
        """What fails before it runs undoes an open transaction all the same."""
        with contextlib.suppress(Exception):
            _lib.call("run", self._handle, "-", "")

    def execute(self, query: object, parameters: object = None) -> DuckDBPyConnection | None:
        text = query.query if isinstance(query, Statement) else str(query)
        with self._lock:
            self._check()
            self._result = None
            if not parameters and _is_empty(text):
                return None
            self._settle()
            try:
                result = self._run(text, parameters)
            except InvalidInputException as error:
                if str(error).endswith("No statement to execute"):
                    return None  # type: ignore[return-value]
                raise
            if result.kind not in {"SELECT", "EXPLAIN"}:
                # Its work is done, and nobody has to fetch the count.
                result.finish()
                if result.kind in {"INSERT", "UPDATE", "DELETE", "MERGE_INTO", "COPY", "CREATE"} and result.columns == ["Count"]:
                    result.rowcount = result.waiting[0][0][0].as_py()
            else:
                # What goes wrong before there are rows goes wrong here, not where they are fetched.
                result.start()
            self._result = result
        return self

    def executemany(self, query: object, parameters: Sequence[object] = ()) -> DuckDBPyConnection:
        if not parameters:
            raise InvalidInputException("Invalid Input Error: executemany requires a non-empty list of parameter sets to be provided")
        with self._lock:
            changed = 0
            for row in parameters:
                self.execute(query, row)
                changed += max(self.rowcount, 0)
            if self._result is not None and self._result.rowcount >= 0:
                self._result.rowcount = changed
        return self

    def sql(self, query: object, *, alias: str = "", params: object = None) -> DuckDBPyRelation | None:
        text = (query.query if isinstance(query, Statement) else str(query)).strip()
        # Nearly everybody asks for one SELECT, and running that finds its mistakes just as well as reading it beforehand.
        if _SELECT.match(text) and (";" not in text or _lib.call("alone", text) == 1):
            statements = [Statement("SELECT", text, [])]
        else:
            try:
                statements = extract_statements(text)
            except ParserException:
                with self._lock:
                    self._check()
                    self._settle()
                    self._turn += 1
                    self._clear()
                    self._spoil()
                raise
        if not statements:
            return None
        last = statements[-1]
        with self._lock:
            self._check()
            self._settle(refuse=len(statements) > 1 or last.type is not StatementType.SELECT)
            for statement in statements[:-1]:
                self._run(statement.query).finish()
            result = self._run(last.query.strip(), params)
            if last.type is StatementType.SELECT:
                return DuckDBPyRelation(self, last.query.strip(), params, alias, result)
            result.finish()
            if result.empty:
                kind = "BIGINT" if result.columns == ["Count"] else "BOOLEAN"
                return DuckDBPyRelation(self, f"SELECT NULL::{kind} AS {_quote(result.columns[0])} LIMIT 0", None, alias, result)
        return self._relation_of(result)

    query = from_query = sql

    def _relation_of(self, result: _Result) -> DuckDBPyRelation:
        """The rows of a statement that cannot run again. Values that Arrow has no type for stand beside the others as lists."""
        apart = [at for at, kind in enumerate(result.types) if _NOT_IN_ARROW.search(str(kind))]
        if not apart and not result.collated:
            return self.from_arrow(result.table())
        raw = result.whole()
        lists = [[row[0] for batch in raw.select([at]).to_batches() for row in _rows(batch, [result.types[at]])] for at in apart]
        rest = [at for at in range(len(result.types)) if at not in apart]
        name = f"\x01arrow_{next(self._names)}"  # which no table of a user is called
        columns = result.collated or ", ".join(f"c{at} AS {_quote(column)}" for at, column in enumerate(result.columns))
        source = f"(SELECT {', '.join(f'unnest(?::{result.types[at]}[]) AS c{at}' for at in apart)})" if apart else ""
        if rest:
            with self._lock:
                self._check()
                self._settle()
                self._lend(name, raw.select(rest).rename_columns([f"c{at}" for at in rest]))
            source = f"{_quote(name)} POSITIONAL JOIN {source}" if apart else _quote(name)
        relation = self.sql(f"FROM (SELECT {columns} FROM {source})", params=lists or None)
        assert relation is not None
        if rest:
            relation._owned = name
        return relation

    # -- results of the last statement

    def _last(self) -> _Result:
        self._check()
        if self._result is None:
            raise InvalidInputException("Invalid Input Error: No open result set")
        return self._result

    def complete(self) -> None:
        """Run the statement of ``execute`` to its end, and forget its rows."""
        with self._lock:
            self._check()
            if self._result is not None:
                for _ in self._result.batches():
                    pass

    def abort(self) -> None:
        """Forget the rows of ``execute`` that nobody has fetched yet."""
        with self._lock:
            self._check()
            if self._result is not None:
                self._result.stop()

    @property
    def description(self) -> list[tuple[Any, ...]] | None:
        result = self._result
        return None if result is None else _describe(result.columns, result.types)

    @property
    def rowcount(self) -> int:
        return -1 if self._result is None else self._result.rowcount

    def fetchone(self) -> tuple[Any, ...] | None:
        return self._last().one()

    def fetchmany(self, size: int = 1) -> list[tuple[Any, ...]]:
        if size < 0:
            raise TypeError("the number of rows cannot be negative")
        return self._last().fetch(size)

    def fetchall(self) -> list[tuple[Any, ...]]:
        result = self._last()
        rows: list[tuple[Any, ...]] = result.fetch(None)
        result.gone = True
        return rows

    def to_arrow_table(self, batch_size: int = 0) -> pa.Table | None:
        with self._lock:
            result = self._last()
            if result.gone:
                return None
            result.gone = True
        return result.table()

    fetch_arrow_table = arrow = to_arrow_table

    def to_arrow_reader(self, batch_size: int = 0) -> pa.RecordBatchReader | None:
        with self._lock:
            if self._last().gone:
                return None
            return self._last().moved().reader(batch_size)

    fetch_record_batch = fetch_arrow_reader = to_arrow_reader

    def pl(self, batch_size: int = 1000000, *, lazy: bool = False) -> Any:
        frame = self._last().polars()
        return frame.lazy() if lazy else frame

    def df(self) -> Any:
        return _pandas(self._last().table())

    fetchdf = fetch_df = df

    # -- the caller's data

    def register(self, name: str, data: object) -> DuckDBPyConnection:
        with self._lock:
            self._check()
            self._settle(refuse=True)
            self._lend(name, data)
            self._registered.add(name.lower())
        return self

    def _lend(self, name: str, data: object) -> None:
        self._turn += 1
        stream = _stream(data)
        out = _lib.ArrowStruct()
        stream._export_to_c(ctypes.addressof(out))
        _lib.call("register", self._handle, name, ctypes.addressof(out))

    def unregister(self, name: str) -> DuckDBPyConnection:
        with self._lock:
            self._check()
            if name.lower() in self._registered:
                self._settle(refuse=True)
                self._run(f"DROP TABLE IF EXISTS temp.{_quote(name)}").finish()
                self._registered.discard(name.lower())
        return self

    def _drop(self, name: str) -> None:
        """Forget data nobody can name any more, at once or, when the connection is busy, before its next statement."""
        self._stale.append(name)
        # The collector may call this in the middle of anything, so it must neither wait nor disturb.
        if self._lock.idle():
            try:
                reading = self._reading() if self._reading is not None else None
                if self._handle and (reading is None or reading.over):
                    self._turn += 1
                    self._clear()
            finally:
                self._lock.__exit__()

    def _clear(self) -> None:
        while self._stale:
            _lib.call("run", self._handle, f"DROP TABLE IF EXISTS temp.{_quote(self._stale.pop())}", "")

    def from_arrow(self, data: object) -> DuckDBPyRelation:
        name = f"\x01arrow_{next(self._names)}"  # which no table of a user is called
        with self._lock:
            self._check()
            self._settle()
            self._lend(name, data)
        relation = self.sql(f"SELECT * FROM {_quote(name)}")
        assert relation is not None
        relation._owned = name
        return relation

    from_df = from_arrow

    def table(self, name: str) -> DuckDBPyRelation:
        """The table `t`, `schema.t` or `"a.b".t`. What is none of these can still be one name as it stands."""
        try:
            relation = self.sql(f"SELECT * FROM {_way(name) or _quote(name)}")
        except CatalogException:
            if _way(name) in ("", _quote(name)):
                raise
            relation = self.sql(f"SELECT * FROM {_quote(name)}")
        assert relation is not None
        return relation

    view = table

    def read_parquet(
        self,
        path_or_buffer: object,
        binary_as_string: bool = False,
        *,
        file_row_number: bool = False,
        filename: bool = False,
        hive_partitioning: bool = False,
        union_by_name: bool = False,
        compression: str | None = None,
    ) -> DuckDBPyRelation:
        several = isinstance(path_or_buffer, (list, tuple))
        paths = [os.fsdecode(path) if isinstance(path, (bytes, os.PathLike)) else path for path in (path_or_buffer if several else [path_or_buffer])]
        if not paths:
            raise InvalidInputException("Invalid Input Error: Please provide a non-empty list or tuple of paths or file-like objects")
        if not all(isinstance(path, str) for path in paths):
            raise TypeError("Can not read from a non file-like object" if not any(hasattr(path, "read") for path in paths) else "read_parquet takes paths, not open files")
        asked = {
            "binary_as_string": binary_as_string,
            "file_row_number": file_row_number,
            "filename": filename,
            "union_by_name": union_by_name,
        }
        options = "".join(f", {name} = true" for name, value in asked.items() if value)
        where = f"[{', '.join(map(literal, paths))}]" if several else literal(paths[0])
        relation = self.sql(f"SELECT * FROM read_parquet({where}, hive_partitioning = {'true' if hive_partitioning else 'false'}{options})")
        assert relation is not None
        return relation

    from_parquet = read_parquet

    def values(self, *rows: Any) -> DuckDBPyRelation:
        relation = self.sql("VALUES " + ", ".join("(" + ", ".join(map(literal, row if isinstance(row, (tuple, list)) else [row])) + ")" for row in rows))
        assert relation is not None
        return relation

    # -- everything else

    def extract_statements(self, query: str) -> list[Statement]:
        self._check()
        return extract_statements(query, self._json_errors)

    def create_function(self, name: str, function: Callable[..., Any], parameters: object = None, return_type: object = None, **_: object) -> DuckDBPyConnection:
        """Accept `initcap`, which the engine has built in, and refuse any other: it cannot call back into Python."""
        probe = "it's a ǆ ßa ΑΣ b2c"
        if name.lower() != "initcap" or function(probe) != probe.title():
            raise NotImplementedException(f"Not implemented Error: Python function {name}")
        self._check()
        return self

    def begin(self) -> DuckDBPyConnection:
        return self.execute("BEGIN")

    def commit(self) -> DuckDBPyConnection:
        with self._lock:
            self._check()
            # Unlike the statement, the call may come without a transaction, and then leaves alone what is being read.
            return self.execute("COMMIT") if _lib.lib.monodons_in_transaction(self._handle) else self

    def rollback(self) -> DuckDBPyConnection:
        return self.execute("ROLLBACK")

    def load_extension(self, name: str, **_: object) -> None: ...

    install_extension = load_extension

    def get_profiling_information(self, format: str = "json") -> str:  # noqa: A002
        self._check()
        _lib.call("profile", self._handle)
        return _lib.text()

    def interrupt(self) -> None:
        with self._gate:
            self._check()
            self._lock.told = True
            _lib.lib.monodons_interrupt(self._session)

    def cursor(self) -> DuckDBPyConnection:
        with self._lock:
            self._check()
            out = ctypes.c_uint64()
            _lib.call("cursor", self._handle, ctypes.byref(out))
            made = DuckDBPyConnection(out.value)
            made._json_errors = self._json_errors
            self._cursors.add(made)
            return self._file.join(made) if self._file else made

    duplicate = cursor

    def close(self) -> None:
        """Closes this connection and the cursors made from it."""
        self._close(True)

    def _close(self, save: bool) -> None:
        cursors, self._cursors = list(self._cursors), weakref.WeakSet()
        first: BaseException | None = None
        for made in cursors:
            try:
                made._close(save and first is None)
            except BaseException as e:
                if first is None:
                    first = e
        try:
            self._shut(save and first is None)
        except BaseException as e:
            if first is None:
                first = e
        if first is not None:
            raise first

    def _shut(self, save: bool = True) -> None:
        # What another thread runs here has nobody left to read it. One interrupt could come between two statements.
        while not self._lock.within(0.01):
            with self._gate:
                if self._handle:
                    _lib.lib.monodons_interrupt(self._session)
        try:
            if not self._handle:
                return
            with self._gate:
                handle, self._handle = self._handle, 0
            self._turn += 1
            self._result = None
            first: BaseException | None = None
            try:
                _lib.call("close" if save else "close_unflushed", handle)
            except BaseException as e:
                first = e
            finally:
                if self._file:
                    try:
                        self._file.left(first is None and save)
                    except BaseException as e:
                        if first is None:
                            first = e
            if first is not None:
                raise first
        finally:
            self._lock.__exit__()

    def __enter__(self) -> DuckDBPyConnection:
        return self

    def __exit__(self, kind: type[BaseException] | None, value: BaseException | None, trace: TracebackType | None) -> None:
        self.close()

    def __del__(self) -> None:
        if getattr(self, "_handle", 0):
            try:
                self._shut()
            except Exception:
                pass


_PART = r'(?:"(?:[^"]|"")+"|[^".]+)'


def _way(name: str) -> str:
    """`schema.t` or `"a.b".t` as SQL, and nothing for a text that is no such way."""
    if not re.fullmatch(rf"{_PART}(\.{_PART})*", name):
        return ""
    return ".".join(part if part[0] == '"' else _quote(part) for part in re.findall(_PART, name))


def _quote(name: str) -> str:
    return '"' + name.replace('"', '""') + '"'


def _describe(columns: list[str], types: list[DuckDBPyType]) -> list[tuple[Any, ...]]:
    return [(name, kind, None, None, None, None, None) for name, kind in zip(columns, types, strict=True)]


def _stream(data: Any) -> pa.RecordBatchReader:
    if isinstance(data, pa.RecordBatchReader):
        return data
    if isinstance(data, pa.RecordBatch):
        data = pa.Table.from_batches([data])
    if type(data).__module__.startswith("polars") and hasattr(data, "collect"):
        data = data.collect()
    if not isinstance(data, pa.Table) and hasattr(data, "to_arrow"):
        data = data.to_arrow()
    if not isinstance(data, pa.Table) and hasattr(data, "to_table"):
        data = data.to_table()
    if not isinstance(data, pa.Table) and type(data).__module__.startswith("pandas"):
        data = pa.Table.from_pandas(data, preserve_index=False)
    if not isinstance(data, pa.Table) and hasattr(data, "__arrow_c_stream__"):
        return pa.RecordBatchReader.from_stream(data)
    if not isinstance(data, pa.Table):
        raise InvalidInputException(f"Invalid Input Error: Python Object \"{type(data).__name__}\" not suitable to be registered as a view")
    return data.to_reader()


def _arguments(query: str, parameters: object) -> str:
    """Parameters as the engine takes them, once they match what the statement names."""
    if parameters is not None and (isinstance(parameters, (str, bytes)) or not hasattr(parameters, "__len__")):
        raise InvalidInputException("Invalid Input Error: Prepared parameters can only be passed as a list or a dictionary")
    if parameters is None and "$" not in query and "?" not in query:
        return ""
    try:
        statements = [statement.named_parameters for statement in extract_statements(query)]
        wanted = {name.lower() for names in statements for name in names}
    except ParserException:
        if parameters is None:
            return ""
        raise
    if any(statements[:-1]):
        raise NotImplementedException("Not implemented Error: Prepared parameters are only supported for the last statement, please split your query up into separate 'execute' calls if you want to use prepared parameters")
    given: Mapping[Any, object]
    if isinstance(parameters, Mapping):
        given = parameters
    else:
        given = {str(at): value for at, value in enumerate(parameters or (), start=1)}  # type: ignore[arg-type]
    have = {str(name).lower() for name in given}
    if any(name[0].isdigit() for name in wanted) and not all(name[0].isdigit() for name in wanted):
        raise NotImplementedException("Not implemented Error: Mixing named and positional parameters is not supported yet")
    if have and not wanted:
        raise BinderException("Binder Error: Parameter/argument count mismatch for prepared statement")
    if extra := sorted(have - wanted):
        raise InvalidInputException(f"Invalid Input Error: Parameter argument/count mismatch, identifiers of the excess parameters: {', '.join(extra)}")
    missing = sorted(wanted - have)
    # What nobody gave a value may be the name of a variable, which the engine knows.
    if missing and (given or any(name[0].isdigit() for name in missing)):
        raise InvalidInputException(f"Invalid Input Error: Values were not provided for the following parameters: {', '.join(missing)}")
    return "".join(f"{_lib.sealed(str(name))}\x1f{_lib.sealed(literal(value))}\x1e" for name, value in given.items())


class DuckDBPyRelation:
    """A query that runs when its rows are asked for."""

    def __init__(self, connection: DuckDBPyConnection, query: str, params: object, alias: str, result: _Result) -> None:
        self._connection = connection
        self._query = query
        self._params = params
        self.alias = alias or "unnamed_relation"
        # The query as it was prepared for its columns, which will do for its rows when they are asked for at once.
        self._open: _Result | None = result
        result.idle = True
        self._made = time.monotonic()
        self._mark = _lib.lib.monodons_mark(connection._handle, 1)
        self.columns = result.columns
        self.types = result.types
        self._owned: str | None = None
        self._owned_by: DuckDBPyRelation | None = None

    dtypes = property(lambda self: self.types)
    type = "QUERY_RELATION"  # noqa: A003

    @property
    def description(self) -> list[tuple[Any, ...]]:
        return _describe(self.columns, self.types)

    @property
    def shape(self) -> tuple[int, int]:
        return (self.query("r", "SELECT count(*) FROM r").fetchall()[0][0], len(self.columns))

    def sql_query(self) -> str:
        return self._query

    def _result(self) -> _Result:
        """The query's result. Each call runs it again and finds what is there by then."""
        connection = self._connection
        with connection._lock:
            connection._check()
            result, self._open = self._open, None
            if result is None or result.turn != connection._turn or result.over or time.monotonic() - self._made > 0.01 or not self._mark or _lib.lib.monodons_mark(connection._handle, 0) != self._mark:
                connection._settle(refuse=True)
                result = connection._run(self._query, self._params)
            result.idle = False
            return result

    def fetchall(self) -> list[tuple[Any, ...]]:
        return self._result().fetch(None)

    def iter_rows(self) -> Iterator[tuple[Any, ...]]:
        yield from self._result().rows()

    __iter__ = iter_rows

    def to_arrow_table(self, batch_size: int = 0) -> pa.Table:
        return self._result().table()

    fetch_arrow_table = arrow = to_arrow_table

    def to_arrow_reader(self, batch_size: int = 0) -> pa.RecordBatchReader:
        with self._connection._lock:
            # The rows of this relation go away with it, so the reader keeps it alive.
            return self._result().reader(batch_size, self)

    fetch_record_batch = fetch_arrow_reader = to_arrow_reader

    def pl(self, batch_size: int = 1000000, *, lazy: bool = False) -> Any:
        frame = self._result().polars()
        return frame.lazy() if lazy else frame

    def df(self) -> Any:
        return _pandas(self.to_arrow_table())

    to_df = df

    def to_dicts(self) -> list[dict[str, Any]]:
        return [dict(zip(self.columns, row, strict=True)) for row in self.fetchall()]

    def _over(self, query: str) -> DuckDBPyRelation:
        relation = self._connection.sql(query, params=self._params)
        assert relation is not None
        relation._owned_by = self
        return relation

    def query(self, name: str, query: str) -> DuckDBPyRelation:
        return self._over(f"WITH {_quote(name)} AS ({self._query}\n) {query}")

    def filter(self, condition: str) -> DuckDBPyRelation:
        return self._over(f"SELECT * FROM ({self._query}\n) WHERE {condition}")

    def project(self, *items: str) -> DuckDBPyRelation:
        return self._over(f"SELECT {', '.join(map(str, items))} FROM ({self._query}\n)")

    select = project

    def aggregate(self, items: str, groups: str = "") -> DuckDBPyRelation:
        return self._over(f"SELECT {items} FROM ({self._query}\n)" + (f" GROUP BY {groups}" if groups else " GROUP BY ALL"))

    def order(self, keys: str) -> DuckDBPyRelation:
        return self._over(f"SELECT * FROM ({self._query}\n) ORDER BY {keys}")

    def limit(self, count: int, offset: int = 0) -> DuckDBPyRelation:
        return self._over(f"SELECT * FROM ({self._query}\n) LIMIT {int(count)} OFFSET {int(offset)}")

    def _do(self, statement: str, params: object = None) -> None:
        connection = self._connection
        with connection._lock:
            connection._check()
            connection._settle(refuse=True)
            connection._run(statement, params).finish()

    def create(self, name: str) -> None:
        if not _way(name):
            raise ParserException(f"Parser Error: This is no name of a table: {name}")
        self._do(f"CREATE TABLE {_way(name)} AS {self._query}", self._params)

    to_table = create

    def create_view(self, name: str, replace: bool = True) -> DuckDBPyRelation:
        self._do(f"CREATE {'OR REPLACE ' if replace else ''}TEMP VIEW {_quote(name)} AS {self._query}")
        # The view outlives this relation, and with it the data both read.
        source: DuckDBPyRelation | None = self
        while source is not None:
            source._owned, source = None, source._owned_by
        view = self._connection.sql(f"SELECT * FROM {_quote(name)}")
        assert view is not None
        return view

    to_view = create_view

    def to_parquet(self, path: str, **_: object) -> None:
        self._do(f"COPY ({self._query}\n) TO {literal(path)} (FORMAT PARQUET)", self._params)

    write_parquet = to_parquet

    def close(self) -> None:
        self._open = None

    def __len__(self) -> int:
        return self.shape[0]

    def __repr__(self) -> str:
        return str(self.limit(20).to_arrow_table())

    def __del__(self) -> None:
        if self._owned and self._connection._handle:
            try:
                self._connection._drop(self._owned)
            except Exception:
                pass


class _File:
    """A database file as this process shares it: everybody who opens it gets a cursor of one idle connection."""

    def __init__(self, key: str, root: DuckDBPyConnection, options: str) -> None:
        self.key, self.root, self.options, self.users = key, root, options, 0

    def join(self, made: DuckDBPyConnection) -> DuckDBPyConnection:
        with _files_lock:
            made._file = self
            self.users += 1
        return made

    def left(self, save: bool = True) -> None:
        with _files_lock:
            self.users -= 1
            if not self.users:
                del _files[self.key]
                self.root._close(save)


_files: dict[str, _File] = {}
_files_lock = threading.RLock()


def connect(database: object = ":memory:", read_only: bool = False, config: Mapping[str, object] | None = None) -> DuckDBPyConnection:
    settings = {"timezone": _local_zone(), **{str(k).lower(): v for k, v in (config or {}).items()}}
    if read_only:
        settings["access_mode"] = "read_only"
    if "lock_configuration" in settings:  # Comes last, wherever it stands: the others would be refused after it.
        settings["lock_configuration"] = settings.pop("lock_configuration")
    options = "".join(f"{_lib.sealed(key)}\x1f{_lib.sealed(_setting(value))}\x1e" for key, value in settings.items())
    path = str(os.fspath(database))  # type: ignore[call-overload]
    if path in ("", ":memory:"):
        return _open("", options, settings)
    # A name behind `:memory:` is a database in memory that this process shares.
    named = path.startswith(":memory:")
    key = path if named else os.path.realpath(path)
    with _files_lock:
        if key not in _files:
            _files[key] = _File(key, _open("" if named else path, options, settings), options)
        elif _files[key].options != options:
            raise ConnectionException("Connection Error: Can't open a connection to same database file with a different configuration than existing connections")
        return _files[key].join(_files[key].root.cursor())


def _open(path: str, options: str, settings: Mapping[str, object]) -> DuckDBPyConnection:
    out = ctypes.c_uint64()
    _lib.call("open", path, options, ctypes.byref(out))
    made = DuckDBPyConnection(out.value)
    made._json_errors = _setting(settings.get("errors_as_json", False)).lower() == "true"
    return made


def _setting(value: object) -> str:
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, (list, tuple)):
        return "\x1d".join(map(str, value))
    return str(value)
