"""Read and verify binary feed records."""
import gzip
import json
import struct
import sys
import zlib
from bisect import bisect_right
from collections import Counter
from decimal import Decimal

HEADER = struct.Struct("<IIIBBBBIIQqqqqq")
VENUES = ("binance", "okx", "kraken")
MASK = (1 << 64) - 1


def records(path):
    opened = gzip.open(path, "rb") if path.endswith(".gz") else open(path, "rb")
    with opened as f:
        magic, version, size = struct.unpack("<8sII", f.read(16))
        assert magic == b"FEEDREC1" and version == 1
        text = f.read(size)
        assert zlib.crc32(text) == struct.unpack("<I", f.read(4))[0]
        while len(head := f.read(HEADER.size)) == HEADER.size:
            fields = HEADER.unpack(head)
            body = f.read(fields[2])
            if len(body) < fields[2]:
                return
            assert fields[0] == 0x31434552 and zlib.crc32(body, zlib.crc32(head[8:])) == fields[1]
            yield fields[3], fields[4], fields[9], body
