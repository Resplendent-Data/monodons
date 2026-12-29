"""Inspect the compressed SQL catalog before writing or exporting it (Python 3.14+)."""
import base64
import re
from compression import zstd
from pathlib import Path


def check_catalog(source):
    matches = re.findall(rb'^pub const LISTING: str = "([A-Za-z0-9+/=]+)"$', source, re.M)
    if len(matches) != 1:
        raise ValueError("Expected one encoded catalog")
    raw = zstd.decompress(base64.b64decode(matches[0], validate=True))
    if re.search(rb"(?i)/(?:users|home|private/var|var/folders)/|[a-z]:\\users\\|https?://[^/\s]+@|s3://", raw):
        raise ValueError("Local path or private address in compressed catalog")
    functions, types, settings = raw.split(b"\x04")
    if not functions or not types:
        raise ValueError("Empty catalog")
    values = {}
    for row in settings.split(b"\x03"):
        name, value, _, _, _, _ = row.decode().split("\x05")
        values[name.lower()] = value
    if values.get("secret_directory") != "" or values.get("timezone") != "UTC":
        raise ValueError("Host-specific default in catalog")
    for key, value in values.items():
        if re.search("proxy|credential|password|access_key|session_token|home_directory|ca_cert_file", key):
            if value not in ("", "\x01"):
                raise ValueError("Unexpected connection default in catalog")
    return [len(part.split(b"\x03")) for part in (functions, types, settings)]


if __name__ == "__main__":
    print("Catalog rows (functions, types, settings):", check_catalog(Path("src/listing.blood").read_bytes()))
