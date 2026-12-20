#!/usr/bin/env python3
"""Validate build properties required for runtime pipe-name patching."""

from pathlib import Path
import sys


ASCII_MARKER = b"QQQWWWEEE"
UTF16_MARKER = "QQQWWWEEE".encode("utf-16le")


def verify(name: str) -> None:
    path = Path(name)
    data = path.read_bytes()
    if not data:
        raise SystemExit(f"empty native shellcode: {path}")
    count = data.count(ASCII_MARKER)
    if count != 1:
        raise SystemExit(
            f"{path}: expected exactly one patchable ASCII marker, found {count}"
        )
    if UTF16_MARKER in data:
        raise SystemExit(f"{path}: unexpected managed UTF-16 pipe marker")


if len(sys.argv) != 3:
    raise SystemExit("usage: verify_native_shellcode.py NATIVE32 NATIVE64")
for artifact in sys.argv[1:]:
    verify(artifact)
print("native shellcode marker verification passed")
