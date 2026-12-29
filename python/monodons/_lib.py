"""The engine's C interface: calls, errors and Arrow structs."""

from __future__ import annotations

import ctypes
import os
import platform
import sys
from pathlib import Path

import pyarrow as pa

from monodons import _errors as errors

_NAME = "libmonodons.dylib" if sys.platform == "darwin" else "libmonodons.so"
_PLACES = [Path(__file__).with_name(_NAME), Path(__file__).parents[2] / "build" / _NAME]
_PATH = os.environ.get("MONODONS_LIB") or next((str(p) for p in _PLACES if p.exists()), str(_PLACES[0]))

# What the library was compiled for on x86; without it the first such instruction would end the process.
_NEEDS = {"avx2", "bmi1", "bmi2", "f16c", "fma", "movbe"}


def _lacking(cpuinfo: str) -> list[str]:
    """What this processor lacks, as far as Linux tells."""
    try:
        with open(cpuinfo) as lines:
            flags = next((set(x.split(":", 1)[1].split()) for x in lines if x.startswith("flags")), _NEEDS)
    except OSError:
        return []
    return sorted(_NEEDS - flags)


if sys.platform == "linux" and platform.machine() == "x86_64" and (_missing := _lacking("/proc/cpuinfo")):
    raise ImportError(f"Monodons needs a processor with AVX2 (x86-64-v3: Intel since 2013, AMD since 2015); this one lacks {', '.join(_missing)}")

lib = ctypes.CDLL(_PATH)
# Newer libraries can skip the dirty retry when closing after a failed end; older ones only have close.
if not hasattr(lib, "monodons_close_unflushed"):
    lib.monodons_close_unflushed = lib.monodons_close
_u64, _u32, _i32, _text, _size = ctypes.c_uint64, ctypes.c_uint32, ctypes.c_int32, ctypes.c_char_p, ctypes.c_size_t
for _name, _result, _args in (
    ("open", _i32, [_text, _size, _text, _size, ctypes.POINTER(_u64)]),
    ("cursor", _i32, [_u64, ctypes.POINTER(_u64)]),
    ("close", _i32, [_u64]),
    ("close_unflushed", _i32, [_u64]),
    ("session", _u64, [_u64]),
    ("begin", None, [_u64]),
    ("interrupt", None, [_u64]),
    ("run", _i32, [_u64, _text, _size, _text, _size]),
    ("columns", _i32, [_u64]),
    ("profile", _i32, [_u64]),
    ("schema", _i32, [_u64, _u64, _u32]),
    ("next", _i32, [_u64, _u64, _u32]),
    ("rest", None, [_u64, _u64, _u64, _u64]),
    ("finish", _i32, [_u64]),
    ("mark", _u64, [_u64, ctypes.c_uint32]),
    ("in_transaction", _u32, [_u64]),
    ("register", _i32, [_u64, _text, _size, _u64]),
    ("statements", _i32, [_text, _size, _i32]),
    ("alone", _i32, [_text, _size]),
    ("tokens", _i32, [_text, _size]),
    ("text", _u64, [ctypes.c_void_p, _size]),
    ("version", None, []),
):
    _call = getattr(lib, f"monodons_{_name}")
    _call.restype, _call.argtypes = _result, _args
lib.blood_last_trap_msg.restype = _text

# Room for an ArrowSchema, ArrowArray or ArrowArrayStream.
ArrowStruct = ctypes.c_int64 * 16


def text() -> str:
    """What the last call on this thread had to say."""
    size = lib.monodons_text(None, 0)
    out = ctypes.create_string_buffer(size + 1)
    lib.monodons_text(out, size)
    return out.raw[:size].decode("utf-8", "replace")


def version() -> str:
    """The version of the library, which the package goes by."""
    lib.monodons_version()
    return text()


def sealed(value: str) -> str:
    """A text that can stand between 0x1e and 0x1f."""
    return value.replace("\x1b", "\x1b0").replace("\x1f", "\x1b1").replace("\x1e", "\x1b2")


def unsealed(value: str) -> str:
    return value.replace("\x1b1", "\x1f").replace("\x1b2", "\x1e").replace("\x1b0", "\x1b") if "\x1b" in value else value


# Connections a fault cut off in the middle of something. They stay claimed for good.
_lost: set[object] = set()


def check(code: int, connection: object = None) -> int:
    """Raise what a call reports, or return its code."""
    if code > 0:
        return code
    if code == -1:
        kind, _, message = text().partition("\x1f")
        raise errors.of(kind, message)
    if code == -5 and connection in _lost:
        raise errors.FatalException("FATAL Error: an internal error ended this connection; open a new one")
    if code == -5:
        raise errors.ResourceInUseException("Resource In Use Error: another thread is using this connection")
    fault = (lib.blood_last_trap_msg() or b"").decode("utf-8", "replace") or text() or "unknown fault"
    _lost.add(connection)
    raise errors.InternalException(f"INTERNAL Error: {fault}")


def call(name: str, *args: object) -> int:
    """Call the engine with strings passed as pointer and length."""
    flat: list[object] = []
    for arg in args:
        if isinstance(arg, str):
            raw = arg.encode("utf-8", "surrogatepass")
            flat += [raw, len(raw)]
        else:
            flat.append(arg)
    return check(getattr(lib, f"monodons_{name}")(*flat), args[0] if args else None)


def read_schema(connection: int, views: bool) -> pa.Schema:
    """What the rows to come are. With `views`, and before the first of them, texts are to come the way Polars keeps them."""
    out = ArrowStruct()
    call("schema", connection, ctypes.addressof(out), views)
    return pa.Schema._import_from_c(ctypes.addressof(out))


def read_batch(connection: int, schema: pa.Schema, every: bool) -> pa.RecordBatch | None:
    """The next rows. `every` says that all of them are going to be taken at once."""
    out = ArrowStruct()
    if call("next", connection, ctypes.addressof(out), every) == 2:
        return None
    return pa.RecordBatch._import_from_c(ctypes.addressof(out), schema)


def read_many(connection: int, schema: pa.Schema) -> tuple[pa.Table, bool]:
    """A good part of the rows that are left, all of which are going to be taken, and whether those were the last."""
    of, out, state = ArrowStruct(), ArrowStruct(), _i32(0)
    schema._export_to_c(ctypes.addressof(of))
    lib.monodons_rest(connection, ctypes.addressof(of), ctypes.addressof(out), ctypes.addressof(state))
    try:
        rows = pa.RecordBatchReader._import_from_c(ctypes.addressof(out)).read_all()
    except (pa.ArrowException, OSError):
        check(state.value, connection)
        raise
    return rows, state.value == 2
