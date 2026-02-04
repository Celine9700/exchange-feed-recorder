"""Called by bench.sh. Uses only the standard library and writes reports/bench.json."""
import json
import os
import platform
import statistics
import subprocess
import sys
import time
from pathlib import Path

MESSAGES = 600_000
RATES = (100_000, 200_000, 300_000, 400_000, 500_000, 600_000, 800_000, 1_000_000)

replay, recording, before = sys.argv[1:4]


def run(program, *arguments):
    return json.loads(subprocess.run([program, *map(str, arguments)], check=True, capture_output=True, text=True).stdout)


def middle(rows, *keys):
    values = []
    for r in rows:
        for k in keys:
            r = r[k]
        values.append(r)
    return {"median": statistics.median(values), "lowest": min(values), "highest": max(values)}


started, load = time.time(), os.getloadavg()[0]
runs = {"now": [], **({"before": []} if before else {})}
for _ in range(7):  # taken in turn, so other work on the computer disturbs both alike
    for name in runs:
        runs[name].append(run(before if name == "before" else replay, "speed", recording, MESSAGES))
assert len({r["final"] for rows in runs.values() for r in rows}) == 1, "the books differ between runs"
speed = {name: {"per_second": middle(rows, "per_second"), "memory_kb": middle(rows, "memory_kb"),
                "ns": {part: {p: middle(rows, "ns", part, p) for p in ("p50", "p99", "p999")} for part in ("all", "binance", "okx", "kraken")}}
         for name, rows in runs.items()}
flood, sustained = [], 0
for rate in RATES:
    row = run(replay, "flood", recording, rate, MESSAGES)
    # Sustained means nothing dropped and 99% of messages in the book within 5 ms, so no queue builds up.
    row["sustained"] = row["dropped"] == 0 and row["receipt_to_book_ns"]["p99"] < 5_000_000
    flood.append(row)
    if not row["sustained"]:
        break
    sustained = rate
cpu = next((line.split(":")[1].strip() for line in open("/proc/cpuinfo") if line.startswith("model name")), "unknown")
report = {"machine": {"cpu": cpu, "threads": os.cpu_count(), "system": platform.system() + " " + platform.release(),
                      "load_before": round(load, 2), "load_after": round(os.getloadavg()[0], 2)},
          "messages": runs["now"][0]["messages"], "runs": 7, "speed": speed, "flood": flood, "highest_sustained_rate_tried": sustained,
          "seconds_taken": round(time.time() - started)}
path = Path(__file__).resolve().parent.parent / "reports" / "bench.json"
path.parent.mkdir(exist_ok=True)
path.write_text(json.dumps(report, indent=1) + "\n")
for name, row in speed.items():
    print(name, "messages per second", round(row["per_second"]["median"]), "p50/p99/p99.9 ns", *(row["ns"]["all"][p]["median"] for p in ("p50", "p99", "p999")),
          "Kraken p50", row["ns"]["kraken"]["p50"]["median"])
for row in flood:
    print(row["asked_per_second"], "per second: dropped", row["dropped"], row["receipt_to_book_ns"], "ok" if row["sustained"] else "too fast")
print("took", report["seconds_taken"], "s")
