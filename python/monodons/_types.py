"""SQL types as Python sees them, and Python values as SQL."""

from __future__ import annotations

import datetime as dt
import math
import uuid
from collections.abc import Mapping
from decimal import Decimal

from monodons._errors import InvalidInputException, NotImplementedException

_ALIASES = {
    "INT": "INTEGER", "INT4": "INTEGER", "INT8": "BIGINT", "LONG": "BIGINT", "INT2": "SMALLINT", "INT1": "TINYINT",
    "TEXT": "VARCHAR", "STRING": "VARCHAR", "CHAR": "VARCHAR", "BPCHAR": "VARCHAR", "BOOL": "BOOLEAN", "LOGICAL": "BOOLEAN",
    "FLOAT8": "DOUBLE", "FLOAT4": "FLOAT", "REAL": "FLOAT", "DATETIME": "TIMESTAMP", "TIMESTAMPTZ": "TIMESTAMP WITH TIME ZONE", "TIMETZ": "TIME WITH TIME ZONE",
    "BYTEA": "BLOB", "BINARY": "BLOB", "VARBINARY": "BLOB", "NUMERIC": "DECIMAL", "SIGNED": "INTEGER",
}


def _parts(text: str) -> list[str]:
    """Split at commas outside brackets and quotes."""
    out, depth, start, quoted = [], 0, 0, ""
    for at, char in enumerate(text):
        if quoted:
            quoted = "" if char == quoted else quoted
        elif char in "\"'":
            quoted = char
        else:
            depth += (char in "([") - (char in ")]")
            if char == "," and depth == 0:
                out.append(text[start:at].strip())
                start = at + 1
    return [*out, text[start:].strip()]


class DuckDBPyType:
    """One SQL type: its text, its ``id`` and the types inside it."""

    __slots__ = ("_text",)

    def __init__(self, text: object) -> None:
        plain = {str: "VARCHAR", int: "BIGINT", float: "DOUBLE", bool: "BOOLEAN", bytes: "BLOB"}
        if isinstance(text, type) and text in plain:
            text = plain[text]
        text = str(text).strip()
        head, paren, rest = text.partition("(")
        name = " ".join(head.upper().split()) if not head.startswith('"') else head
        name = _ALIASES.get(name, name)
        if name == "DECIMAL" and not paren:
            name = "DECIMAL(18,3)"
        self._text = f"{name}{paren}{rest}" if not text.endswith("]") else text

    @property
    def id(self) -> str:
        if self._text.endswith("]"):
            return "list" if self._text.endswith("[]") else "array"
        if self._text == '"NULL"':
            return "null"
        head = self._text.partition("(")[0].strip().lower()
        return {"json": "varchar"}.get(head, head)

    @property
    def children(self) -> list[tuple[str, object]]:
        text, kind = self._text, self.id
        if kind == "list":
            return [("child", DuckDBPyType(text[:-2]))]
        if kind == "array":
            base, _, size = text[:-1].rpartition("[")
            return [("child", DuckDBPyType(base)), ("size", int(size))]
        if text in {"TUPLE", "STRUCT"}:
            return []
        if "(" not in text:
            raise InvalidInputException(f"Invalid Input Error: This type is not nested so it doesn't have children")
        inner = text[text.index("(") + 1 : -1]
        if kind == "decimal":
            precision, scale = inner.split(",")
            return [("precision", int(precision)), ("scale", int(scale))]
        if kind == "map":
            key, value = _parts(inner)
            return [("key", DuckDBPyType(key)), ("value", DuckDBPyType(value))]
        if kind == "tuple":
            return [(f"element{at}", DuckDBPyType(part)) for at, part in enumerate(_parts(inner), 1)]
        out: list[tuple[str, object]] = []
        for part in _parts(inner):
            if part.startswith('"'):
                end = 1
                while part[end] != '"' or part[end : end + 2] == '""':
                    end += 2 if part[end] == '"' else 1
                out.append((part[1:end].replace('""', '"'), DuckDBPyType(part[end + 1 :])))
            else:
                name, _, kind_text = part.partition(" ")
                out.append((name, DuckDBPyType(kind_text)))
        return out

    def __str__(self) -> str:
        return self._text

    __repr__ = __str__

    def __eq__(self, other: object) -> bool:
        if isinstance(other, str):
            return self._text.lower() == str(DuckDBPyType(other)).lower()
        return isinstance(other, DuckDBPyType) and self._text == other._text

    def __hash__(self) -> int:
        return hash(self._text)


def quote_text(value: str) -> str:
    try:
        value.encode()
    except UnicodeEncodeError as e:
        raise InvalidInputException(f"Invalid Input Error: Python Conversion Failure: cannot encode str as UTF-8, surrogate {value[e.start]!r} at position {e.start} is not allowed") from None
    return "'" + value.replace("'", "''") + "'"


def _kind(value: object) -> object:
    """What two values of a list must share for it to be written as one of SQL."""
    return (type(value), value.tzinfo is None) if isinstance(value, (dt.datetime, dt.time)) else type(value)


def literal(value: object) -> str:
    """Write a parameter's value as SQL."""
    if value is None:
        return "NULL"
    if isinstance(value, bool):
        return "TRUE" if value else "FALSE"
    if isinstance(value, int):
        number = int(value)
        if not -(2**127) <= number < 2**128:
            raise InvalidInputException(f"Invalid Input Error: Python integer too large for 128-bit integer type: {number}")
        # The smallest numbers of a type are written as something larger with a minus.
        kind = {-(2**31): "INTEGER", -(2**63): "BIGINT", -(2**127): "HUGEINT"}.get(number) or ("UBIGINT" if 2**63 <= number < 2**64 else "")
        return f"CAST('{number}' AS {kind})" if kind else str(number) if number >= 0 else f"({number})"
    if isinstance(value, float):
        return f"CAST('{value!r}' AS DOUBLE)" if math.isfinite(value) else f"CAST('{'nan' if value != value else 'inf' if value > 0 else '-inf'}' AS DOUBLE)"
    if isinstance(value, str):
        return quote_text(str(value))
    if isinstance(value, Decimal):
        sign, digits, exponent = value.as_tuple()
        if not isinstance(exponent, int):
            return f"CAST('{'nan' if value.is_nan() else 'inf' if value > 0 else '-inf'}' AS FLOAT)"
        scale = max(0, -exponent)
        width = len(digits) + max(0, exponent) if scale <= len(digits) else scale + 1
        return f"CAST('{value:f}' AS DECIMAL({max(width, 1)},{scale}))" if width <= 38 else literal(float(value))
    if isinstance(value, dt.datetime):
        kind = "TIMESTAMP" if value.tzinfo is None else "TIMESTAMPTZ"
        return f"CAST('{value.isoformat(' ')}' AS {kind})"
    if isinstance(value, dt.date):
        return f"CAST('{value.isoformat()}' AS DATE)"
    if isinstance(value, dt.time):
        return f"CAST('{value.isoformat()}' AS {'TIME' if value.utcoffset() is None else 'TIMETZ'})"
    if isinstance(value, dt.timedelta):
        return f"(to_days({value.days}) + to_microseconds({value.seconds * 1000000 + value.microseconds}))"
    if isinstance(value, (bytes, bytearray, memoryview)):
        return "CAST('" + "".join(f"\\x{byte:02X}" for byte in bytes(value)) + "' AS BLOB)"
    if isinstance(value, uuid.UUID):
        return f"CAST('{value}' AS UUID)"
    if isinstance(value, Mapping):
        if not value:
            return "MAP {}"
        if "" in value:
            raise NotImplementedException("Not implemented Error: a struct with a field without a name as a parameter")
        if set(value) == {"key", "value"} and all(v is None or isinstance(v, (list, tuple)) for v in value.values()) and None in value.values():
            return "MAP(NULL, NULL)"
        if set(value) == {"key", "value"} and all(isinstance(v, (list, tuple)) for v in value.values()) and len(value["key"]) == len(value["value"]):
            return f"MAP({literal(value['key'])}, {literal(value['value'])})"
        return "{" + ", ".join(f"{quote_text(str(k))}: {literal(v)}" for k, v in value.items()) + "}"
    if isinstance(value, (list, tuple)):
        items, kinds = ", ".join(map(literal, value)), {_kind(item) for item in value if item is not None}
        plain = len(kinds) < 2 and not any(isinstance(item, (list, tuple, Mapping)) or isinstance(item, int) and item >= 2**63 for item in value)
        return f"[{items}]" if plain else f"given_list({items})"
    if hasattr(value, "item"):
        return literal(value.item())
    raise NotImplementedException(f"Not implemented Error: Unable to transform python value of type '{type(value)}' to DuckDB LogicalType")
