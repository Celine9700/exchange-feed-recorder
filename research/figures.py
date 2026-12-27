"""Draws the two figures from reports/test.json."""
import json
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt

ROOT = Path(__file__).resolve().parent.parent
NAMES = {"binance": "Binance", "okx": "OKX", "kraken": "Kraken"}
COLORS = {"binance": "#E69F00", "okx": "#0072B2", "kraken": "#009E73"}
MARKERS = {"binance": "o", "okx": "s", "kraken": "^"}
plt.rcParams.update({"font.size": 11, "axes.spines.top": False, "axes.spines.right": False, "figure.dpi": 150})
report = json.loads((ROOT / "reports" / "test.json").read_text(encoding="utf-8"))

fig, ax = plt.subplots(figsize=(8, 3.8), layout="constrained")
labels = []
for y, r in enumerate(sorted(report["pairs"], key=lambda r: r["value"])):
    added = r["added"][0]
    ax.errorbar(100 * r["value"], y, xerr=[[100 * (r["value"] - r["low"])], [100 * (r["high"] - r["value"])]], fmt=MARKERS[added], color=COLORS[added], capsize=4, markersize=7)
    labels.append(f"{NAMES[r['target']]}, adding {NAMES[added]}")
ax.set_yticks(range(len(labels)), labels)
ax.axvline(0, color="0.4", lw=1)
ax.set_xlabel("Extra share of the next 500 ms move explained, percentage points\n(test part, bars are 95% intervals)")
ax.grid(axis="x", color="0.9")
ax.set_axisbelow(True)
ax.set_ylabel("Forecast for")
fig.savefig(ROOT / "figures" / "who-leads.png")

fig, ax = plt.subplots(figsize=(8, 4), layout="constrained")
pair = "binance then kraken"
for clock, color, style, label in (("receipt", "#0072B2", "-", "When this computer received them"), ("venue", "#D55E00", "--", "Venues' own timestamps")):
    c = report["lead_curves"][clock][pair]
    ax.plot(c["lag_ms"], c["correlation"], style, color=color, lw=2, label=label)
    top = max(range(len(c["lag_ms"])), key=lambda i: c["correlation"][i])
    ax.plot(c["lag_ms"][top], c["correlation"][top], "o", color=color)
ax.axvline(0, color="0.4", lw=1)
ax.set_xlabel("Milliseconds Kraken moves after Binance (negative means before)")
ax.set_ylabel("Correlation of 100 ms price moves")
ax.legend(frameon=False, loc="upper left")
ax.grid(color="0.92")
fig.savefig(ROOT / "figures" / "two-clocks.png")
