"""A second, separate order book in plain Python, checked against the C++ one.

It shares no code with the C++ program: it reads the recording with struct, uses exact Decimal
arithmetic and sorts whole dictionaries. It compares three things.
1. Book hashes: its own hash of every price and size against each live checkpoint.
2. Kraken's checksum on every update, computed from the text the venue sent.
3. Two channels of one venue against each other: the best price in the depth book against the
   separate best-price channel at the same update id (Binance and OKX).
"""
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


def units(text):
    return int(Decimal(text) * 100_000_000)


def digits(number):
    return format(number, "f").replace(".", "").lstrip("0")


class Reference:
    def __init__(self):
        self.books = [None, None, None]     # (bids, asks) as {Decimal price: Decimal size}
        self.sequence = [None, None, None]
        self.buffer = []
        self.quotes = [([], []), ([], [])]  # update ids and best prices from the quote channels
        self.waiting = [[], []]             # book tops not yet compared with a quote
        self.count = Counter()

    def lose(self, v):
        self.books[v] = self.sequence[v] = None
        if v == 0:
            self.buffer = []

    @staticmethod
    def apply(book, bids, asks):
        for side, changes in zip(book, (bids, asks)):
            for price, size, *_ in changes:
                price, size = Decimal(price), Decimal(size)
                if size:
                    side[price] = size
                else:
                    side.pop(price, None)

    def message(self, kind, v, body):
        if kind in (5, 6):
            self.lose(v)
            if v < 2:
                self.quotes[v], self.waiting[v] = ([], []), []
        elif kind == 2:
            self.binance_snapshot(json.loads(body))
        elif kind == 1 and body != b"pong":
            data = json.loads(body, parse_float=Decimal, parse_int=Decimal if v == 2 else int)
            (self.binance, self.okx, self.kraken)[v](data)

    def binance(self, message):
        data = message["data"]
        if message["stream"].endswith("bookTicker"):
            self.quote(0, data["u"], [data["b"], data["B"]], [data["a"], data["A"]])
        elif "@depth" in message["stream"]:
            if self.books[0] is None:
                if self.buffer and data["U"] != self.buffer[-1]["u"] + 1:
                    self.buffer = []
                self.buffer.append(data)
            elif data["u"] > self.sequence[0]:
                if data["U"] > self.sequence[0] + 1:
                    self.lose(0)
                    self.buffer = [data]
                    return
                self.apply(self.books[0], data["b"], data["a"])
                self.sequence[0] = data["u"]
                self.compare_quote(0)

    def binance_snapshot(self, data):
        if self.books[0] is not None or not self.buffer or data["lastUpdateId"] < self.buffer[0]["U"]:
            return
        self.books[0] = ({}, {})
        self.apply(self.books[0], data["bids"], data["asks"])
        self.sequence[0] = data["lastUpdateId"]
        for event in self.buffer:
            if event["u"] > self.sequence[0]:
                self.apply(self.books[0], event["b"], event["a"])
                self.sequence[0] = event["u"]
        self.buffer = []

    def okx(self, message):
        channel = message.get("arg", {}).get("channel")
        if "data" not in message or channel == "trades":
            return
        for data in message["data"]:
            if channel == "bbo-tbt":
                if data["bids"] and data["asks"]:
                    self.quote(1, data["seqId"], data["bids"][0][:2], data["asks"][0][:2])
                continue
            if message["action"] == "snapshot":
                self.books[1] = ({}, {})
            elif self.books[1] is None:
                continue
            elif data["prevSeqId"] != self.sequence[1]:
                self.lose(1)
                continue
            self.apply(self.books[1], data["bids"], data["asks"])
            self.sequence[1] = data["seqId"]
            self.compare_quote(1)

    def kraken(self, message):
        if message.get("channel") != "book":
            return
        for data in message["data"]:
            if message["type"] == "snapshot":
                self.books[2] = ({}, {})
            elif self.books[2] is None:
                continue
            bids, asks = self.books[2]
            self.apply(self.books[2], *([(x["price"], x["qty"]) for x in data[s]] for s in ("bids", "asks")))
            for price in sorted(bids, reverse=True)[100:]:
                del bids[price]
            for price in sorted(asks)[100:]:
                del asks[price]
            text = "".join(digits(p) + digits(asks[p]) for p in sorted(asks)[:10])
            text += "".join(digits(p) + digits(bids[p]) for p in sorted(bids, reverse=True)[:10])
            self.sequence[2] = int(data["checksum"])
            self.count["kraken_checksums"] += 1
            if zlib.crc32(text.encode()) != self.sequence[2]:
                self.count["kraken_checksum_errors"] += 1
                self.lose(2)

    def quote(self, v, sequence, bid, ask):
        """The last quote sent at or before a book's update id must be the top of that book.
        Quotes have their own channel, so a book waits here until a later quote has arrived."""
        ids, values = self.quotes[v]
        while self.waiting[v] and self.waiting[v][0][0] < sequence:
            at, top = self.waiting[v].pop(0)
            i = bisect_right(ids, at) - 1
            if i < 0:
                self.count[VENUES[v] + "_quote_unknown"] += 1
                continue
            self.count[VENUES[v] + "_quote_compared"] += 1
            if top != values[i]:
                self.count[VENUES[v] + "_quote_different"] += 1
        ids.append(sequence)
        values.append([Decimal(x) for x in bid + ask])
        if len(ids) > 5000:
            del ids[:2500], values[:2500]

    def compare_quote(self, v):
        bids, asks = self.books[v]
        bid, ask = max(bids), min(asks)
        self.waiting[v].append((self.sequence[v], [bid, bids[bid], ask, asks[ask]]))

    def book_hash(self, v):
        h = 0x9E3779B97F4A7C15

        def mix(x):
            nonlocal h
            h = ((h ^ x) * 0xFF51AFD7ED558CCD) & MASK
            h ^= h >> 32

        bids, asks = self.books[v] or ({}, {})
        for price in sorted(bids, reverse=True):
            mix(units(price)), mix(units(bids[price]))
        mix(0xB1D5A5C5)
        for price in sorted(asks):
            mix(units(price)), mix(units(asks[price]))
        return f"{h:016x}"


def compare(path, limit=0):
    book = Reference()
    for kind, venue, index, body in records(path):
        if limit and index >= limit:
            break
        if kind == 7:
            for v, line in enumerate(body.decode().splitlines()):
                live = dict(x.split("=") for x in line.split()[1:])
                book.count["books_compared"] += 1
                same = live["book"] == book.book_hash(v) and (live["valid"] == "1") == (book.books[v] is not None)
                book.count["books_different"] += not same
        elif venue < 3:
            book.message(kind, venue, body)
            book.count["records"] += 1
    keys = ("books_different", "kraken_checksum_errors", "binance_quote_different", "okx_quote_different")
    return dict(book.count) | {k: book.count[k] for k in keys}


if __name__ == "__main__":
    print(json.dumps(compare(sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 0), indent=2))
