"""python3 research/report.py <build folder> <session> <cuts> <polling> <sleeping>

Runs the C++ checks on finished recordings and saves reports/engineering.json. Standard library only.
"""
import json
import statistics
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
build, session, cuts, polling, sleeping = sys.argv[1:6]


def run(program, *arguments, allowed=(0,)):
    done = subprocess.run([f"{build}/{program}", *arguments], capture_output=True, text=True)
    if done.returncode not in allowed:
        sys.exit(done.stderr)
    return json.loads(done.stdout)


def recovery(stats, reason):
    out = {}
    for venue in ("binance", "okx", "kraken"):
        ms = sorted((i["end_ns"] - i["begin_ns"]) / 1e6 for i in stats["intervals"] if i["venue"] == venue and i["reason"] == reason)
        if ms:
            out[venue] = {"times": len(ms), "median_ms": round(statistics.median(ms), 1), "slowest_ms": round(ms[-1], 1)}
    return out


live = run("replay", "stats", session)
forced = run("replay", "stats", cuts)
report = {
    "session": {"replay": run("replay", "verify", session), "live_delay_ns": live["receipt_to_book_ns"], "busiest_second": live["busiest_second"],
                "periods_without_a_book": [i for i in live["intervals"] if i["reason"] != "start"]},
    "forced_cuts": {"label": "connections cut on purpose, one every ten seconds", "replay": run("replay", "verify", cuts), "recovery": recovery(forced, "disconnected")},
    "waking_the_book_thread": {"busy polling": run("replay", "stats", polling)["receipt_to_book_ns"], "sleeping": run("replay", "stats", sleeping)["receipt_to_book_ns"]},
    "injected_faults": run("faults", session, "400000", "200"),
}
path = ROOT / "reports" / "engineering.json"
path.write_text(json.dumps(report, indent=1) + "\n")
print(json.dumps({k: v for k, v in report["forced_cuts"].items() if k == "recovery"} | report["waking_the_book_thread"] | {"live": live["receipt_to_book_ns"]["all"]}, indent=1))
