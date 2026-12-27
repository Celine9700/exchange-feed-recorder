"""python3 research/pauses.py <recording>: finds every time the computer slept or stalled.

It reads only times, record types and connection events, never a price, so it can run before the
study. A recording made while a laptop sleeps has a monotonic clock that stops, sockets that died
unnoticed and wall time that jumps. Standard library only. Saves reports/pauses.json.
"""
import json
import struct
import sys
from pathlib import Path

HEADER = struct.Struct("<IIIBBBBIIQqqqqq")
NAMES = ("binance", "okx", "kraken")
S = 1_000_000_000
GUARD = 60 * S          # removed on each side
JUMP = 1 * S            # change in wall minus monotonic, or in venue minus monotonic, between neighbours
SILENCE = 2 * S         # nothing from any venue
ROOT = Path(__file__).resolve().parent.parent


def headers(path):
    """Type, venue, index, monotonic, wall, venue time and book delay of each record. Skips payloads."""
    with open(path, "rb", buffering=1 << 20) as f:
        _, _, size = struct.unpack("<8sII", f.read(16))
        f.seek(20 + size)
        while len(head := f.read(HEADER.size)) == HEADER.size:
            h = HEADER.unpack(head)
            body = f.read(h[2])
            if len(body) < h[2]:
                return
            yield h[3], h[4], h[9], h[10], h[11], h[12], h[8], body if h[3] == 8 else b""


def find(rows):
    """One pass over the headers. Times in the result are monotonic nanoseconds."""
    events, intervals, delays_after = [], [], {}
    before = None                          # monotonic and wall time of the last record
    last = [None] * 3                      # monotonic time of each venue's last message
    offset = [None] * 3                    # venue time minus monotonic time
    longest = [0, 0, 0]
    first = end = 0
    jumped = None                          # the newest wall jump, until every venue has reconnected
    for kind, v, index, mono, wall, venue_time, delay, body in rows:
        if kind == 8:
            intervals.append(json.loads(body))
        if kind > 6:
            continue
        first = first or mono
        if before:
            jump, quiet = (wall - mono) - (before[1] - before[0]), mono - before[0]
            if abs(jump) > JUMP or quiet > SILENCE:
                events.append({"why": "wall clock jumped" if abs(jump) > JUMP else "no messages at all", "from": before[0], "to": mono, "index": index,
                               "wall_before": before[1], "wall_after": wall, "slept_s": round(jump / S, 3), "silent_s": round(quiet / S, 3)})
                jumped = {"index": index, "mono": mono, "open": {0, 1, 2}, "seen": [0, 0, 0], "still_on_ms": [None] * 3}
                events[-1]["after"] = jumped
        if kind == 5:
            events.append({"why": f"{NAMES[v]} disconnected", "from": mono, "to": mono, "index": index})
            if jumped and v in jumped["open"]:
                jumped["open"].discard(v)
                jumped["still_on_ms"][v] = round((mono - jumped["mono"]) / 1e6, 1)
            offset[v] = last[v] = None
        if kind == 4:
            events.append({"why": f"{NAMES[v]} connected", "from": mono, "to": mono, "index": index})
            if jumped:                     # it was already down when the jump came
                jumped["open"].discard(v)
        if kind == 1:
            if jumped and v in jumped["open"]:
                jumped["seen"][v] += 1
            if last[v]:
                longest[v] = max(longest[v], mono - last[v])
            last[v] = mono
            delays_after[index] = delay
            if venue_time:
                now = venue_time - mono
                if offset[v] is not None and abs(now - offset[v]) > JUMP:
                    events.append({"why": f"{NAMES[v]} time jumped against ours", "from": mono, "to": mono, "index": index, "by_s": round((now - offset[v]) / S, 3)})
                offset[v] = now
        before, end = (mono, wall), mono
    return events, intervals, first, end, longest


def stretches(events, first, end, all_valid_from):
    """What is left between the events once a guard is taken off each side."""
    out, begin = [], max(first, all_valid_from)
    for e in sorted((e for e in events if e["to"] > begin), key=lambda e: e["from"]):
        if e["from"] - GUARD > begin:
            out.append([begin, e["from"] - GUARD])
        begin = max(begin, e["to"] + GUARD)
    if end > begin:
        out.append([begin, end])
    return [s for s in out if s[1] - s[0] > 5 * 60 * S]   # shorter pieces hold little beyond their first minute


def clock_rate(rows, pieces):
    """How fast this computer's monotonic clock ran against each venue's clock in each stretch."""
    samples = [[[] for _ in NAMES] for _ in pieces]
    for kind, v, _, mono, _, venue_time, _, _ in rows:
        if kind == 1 and venue_time:
            for k, (a, b) in enumerate(pieces):
                if a <= mono < b:
                    samples[k][v].append((mono, venue_time))
    out = []
    for piece in samples:
        row = {}
        for v, s in enumerate(piece):
            # The least delayed message of the first and the last minute, so network delay cancels.
            head = min((m - t, m) for m, t in s if m < s[0][0] + 60 * S)
            tail = min((m - t, m) for m, t in s if m > s[-1][0] - 60 * S)
            row[NAMES[v]] = round(1 + (tail[0] - head[0]) / (tail[1] - head[1]), 6)
        out.append(row)
    return out


if __name__ == "__main__":
    path = sys.argv[1]
    events, intervals, first, end, longest = find(headers(path))
    start = max(i["end_ns"] for i in intervals if i["reason"] == "start")
    pieces = stretches(events, first, end, start)
    for e in events:
        if "after" in e:
            a = e.pop("after")
            e["messages_before_reconnecting"] = dict(zip(NAMES, a["seen"]))
            e["old_book_stayed_on_ms"] = dict(zip(NAMES, a["still_on_ms"]))
    report = {"recorded_monotonic_s": round((end - first) / S, 1), "guard_s": GUARD // S, "stretches_ns": pieces,
              "usable_s": [round((b - a) / S, 1) for a, b in pieces], "usable_hours": round(sum(b - a for a, b in pieces) / S / 3600, 3),
              "monotonic_clock_rate": clock_rate(headers(path), pieces), "longest_silence_ms_while_connected": [round(x / 1e6, 1) for x in longest],
              "first_ns": first, "events": events}
    out = Path(sys.argv[2]) if len(sys.argv) > 2 else ROOT / "reports" / "pauses.json"
    out.write_text(json.dumps(report, indent=1) + "\n")
    print(json.dumps({k: v for k, v in report.items() if k != "events"}))
    for e in events:
        if e["index"] > 1000:
            print(round((e["to"] - first) / S, 2), {k: v for k, v in e.items() if k not in ("from", "to")})
