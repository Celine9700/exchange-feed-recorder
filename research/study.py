"""python research/study.py <fit|test> <export folder> <pauses.json> [report]: the study in protocol.json."""
import json
import os
import sys
from pathlib import Path

import numpy as np

from market import MS, S, VENUES, load, transit
from trading import follow_forecast, waiting_orders

ROOT = Path(__file__).resolve().parent.parent
PLAN = json.loads((ROOT / "protocol.json").read_text(encoding="utf-8"))
HORIZONS = PLAN["target"]["horizons_ms"]
STEP = PLAN["decisions"]["every_ms"] * MS
BLOCK = PLAN["uncertainty"]["block_s"] * S
USEFUL = 0.01  # the gain the protocol calls useful


def decisions(stretch):
    """Every decision time of one stretch: a minute of history before the first, two seconds after the last."""
    return np.arange(stretch.offset + 60 * S, stretch.offset + stretch.length - 2 * S, STEP)


def split(stretches, share=0.6):
    """Decision times to fit and to score, one array of each per stretch. The cut falls at `share` of
    all decisions in order, and scoring starts a minute after it."""
    times = [decisions(s) for s in stretches]
    cut = int(share * sum(len(t) for t in times))
    fit, score = [], []
    for t in times:
        k = min(max(cut, 0), len(t))
        fit.append(t[:k])
        score.append(t[k + (60 * S // STEP if 0 < k < len(t) else 0):])
        cut -= len(t)
    return fit, score


def inner(fit):
    """Splits the fit part again, 80/20, to try things out without touching the test part."""
    cut = int(0.8 * sum(len(t) for t in fit))
    first, second = [], []
    for t in fit:
        k = min(max(cut, 0), len(t))
        first.append(t[:k])
        second.append(t[k + (60 * S // STEP if 0 < k < len(t) else 0):])
        cut -= len(t)
    return first, second


def gap(venues, target, other, times, delay):
    """The other mid minus the target's, less its average over the past minute."""
    def raw(at):
        return 1e4 * (venues[other].mid_at(at - delay) / venues[target].mid_at(at) - 1)
    past = np.arange(times[0] - 60 * S + STEP, times[-1] + 1, STEP)
    value = raw(past)
    known = np.isfinite(value)
    total = np.concatenate([[0.0], np.cumsum(np.where(known, value, 0))])
    count = np.concatenate([[0], np.cumsum(known)])
    width = 60 * S // STEP
    with np.errstate(invalid="ignore", divide="ignore"):
        average = (total[width:] - total[:-width]) / (count[width:] - count[:-width])
    return value[width - 1:] - average


def inputs(venues, target, others, times, delay=0):
    parts = [venues[target].features(times)]
    for o in others:
        parts += [venues[o].features(times - delay), gap(venues, target, o, times, delay)[:, None]]
    return np.hstack(parts)


def outcome(venue, times, horizon):
    return 1e4 * (venue.mid_at(times + horizon * MS) / venue.mid_at(times) - 1)


class Ridge:
    def __init__(self, x, y):
        self.choices = {}
        cut = int(0.8 * len(y))
        for penalty in PLAN["model"]["penalties"]:
            self.fit(x[:cut], y[:cut], penalty)
            self.choices[penalty] = float(np.mean((y[cut:] - self.predict(x[cut:])) ** 2))
        self.penalty = min(self.choices, key=self.choices.get)
        self.fit(x, y, self.penalty)

    def fit(self, x, y, penalty):
        self.mean, self.scale = x.mean(0), x.std(0)
        self.scale[self.scale == 0] = 1
        z = self.scaled(x)
        self.level = y.mean()
        self.center = z.mean(0)
        z -= self.center
        self.weights = np.linalg.solve(z.T @ z + penalty * np.eye(z.shape[1]), z.T @ (y - self.level))

    def scaled(self, x):
        return np.clip((x - self.mean) / self.scale, -5, 5)

    def predict(self, x):
        return self.level + (self.scaled(x) - self.center) @ self.weights


def bootstrap(times, top, bottom=None, seed=PLAN["uncertainty"]["seed"], draws=PLAN["uncertainty"]["draws"]):
    """Mean of top (or sum of top over sum of bottom), redrawn in whole blocks of time."""
    bottom = np.ones(len(top)) if bottom is None else bottom
    _, block = np.unique((times - times[0]) // BLOCK, return_inverse=True)
    a, b = np.bincount(block, top), np.bincount(block, bottom)
    pick = np.random.default_rng(seed).integers(0, len(a), (draws, len(a)))
    drawn = a[pick].sum(1) / b[pick].sum(1)
    low, high = np.percentile(drawn, [2.5, 97.5])
    return {"value": float(a.sum() / b.sum()), "low": float(low), "high": float(high),
            "p": float((1 + np.sum(drawn <= 0)) / (1 + draws)), "blocks": len(a)}


def holm(results):
    """Adds the corrected p-value to each result."""
    ranked, worst = sorted(results, key=lambda r: r["p"]), 0
    for i, r in enumerate(ranked):
        worst = max(worst, min(1.0, (len(ranked) - i) * r["p"]))
        r["p_holm"] = worst


def compare(stretches, fit, score, target, others, horizon, delay=0, keep=None, keep_models=None):
    """Error with the venue's own features against error with the other venues added."""
    own = 9
    parts = []
    for pieces in (fit, score):
        x, y, when, asked = [], [], [], 0
        for stretch, times in zip(stretches, pieces):
            if len(times) == 0:
                continue
            a, b = inputs(stretch.venues, target, others, times, delay), outcome(stretch.venues[target], times, horizon)
            good = np.isfinite(a).all(1) & np.isfinite(b)
            if keep:
                good &= keep(stretch.venues, times)
            asked += len(times)
            x.append(a[good]), y.append(b[good]), when.append(times[good])
        parts.append((np.vstack(x), np.concatenate(y), np.concatenate(when), asked))
    (x, y, _, _), (u, w, t, asked) = parts
    same, more = Ridge(x[:, :own], y), Ridge(x, y)
    error_same, error_more = (w - same.predict(u[:, :own])) ** 2, (w - more.predict(u)) ** 2
    total = float((w**2).sum())
    result = {"target": VENUES[target], "added": [VENUES[o] for o in others], "horizon_ms": horizon, "delay_ms": delay // MS,
              "fit_rows": len(y), "test_rows": len(w), "test_excluded": asked - len(w), "moved_share": round(float(np.mean(w != 0)), 4),
              "r2_same": 1 - float(error_same.sum()) / total, "r2_more": 1 - float(error_more.sum()) / total,
              "penalties": [same.penalty, more.penalty], **bootstrap(t, error_same - error_more, w**2)}
    if keep_models is not None:
        keep_models[(target, horizon)] = more
    return result


def lead_curve(stretches, score, first, other):
    """Correlation between one venue's 100 ms moves and the other's 100 ms moves some time later."""
    lags = np.arange(-60, 61)
    moves = [[], []]
    for stretch, times in zip(stretches, score):
        if len(times) == 0:
            continue
        grid = np.arange(times[0], times[-1], 10 * MS)
        for k, v in enumerate((first, other)):
            mid = np.log(stretch.venues[v].mid_at(grid))
            move = mid[10:] - mid[:-10]
            moves[k] += [np.nan_to_num(move - np.nanmean(move)), np.zeros(len(lags))]  # zeros keep stretches apart
    a, b = (np.concatenate(m) for m in moves)
    values = [float(np.mean(a[max(0, -k):len(a) - max(0, k)] * b[max(0, k):len(b) - max(0, -k)])) for k in lags]
    values = np.array(values) / (a.std() * b.std())
    return {"lag_ms": (lags * 10).tolist(), "correlation": np.round(values, 5).tolist(), "peak_ms": int(lags[np.argmax(values)] * 10)}


def fresh(venues, times):
    return np.all([times - v.t[np.maximum(v.at(times), 0)] <= S for v in venues], axis=0)


def study(folder, pauses, testing):
    stretches = load(folder, pauses)
    fit, score = split(stretches)
    if not testing:
        fit, score = inner(fit)
    others = {v: [o for o in range(3) if o != v] for v in range(3)}
    models = {}

    def run(**extra):
        return [compare(stretches, fit, score, v, others[v], h, **extra) for h in HORIZONS for v in range(3)]

    def hours(pieces):
        return [round(len(t) * STEP / S / 3600, 3) for t in pieces]

    report = {"part": "test" if testing else "last fifth of the fit part", "usable_hours": pauses["usable_hours"],
              "long_enough": pauses["usable_hours"] >= 4, "hours_in_each_stretch": {"fit": hours(fit), "scored": hours(score)}}
    report["main"] = run(keep_models=models)
    primary = [r for r in report["main"] if r["horizon_ms"] == 500]
    holm(primary)
    for r in primary:
        r["useful"] = r["value"] >= USEFUL and r["p_holm"] < 0.05
    report["pairs"] = [compare(stretches, fit, score, v, [o], 500) for v in range(3) for o in others[v]]
    holm(report["pairs"])
    report["fresh_quotes_only"] = run(keep=fresh)
    report["delayed"] = [r for d in (5, 20, 100) for r in run(delay=d * MS)]
    report["clocks"], report["lead_curves"] = {}, {}
    pairs = ((0, 1), (0, 2), (1, 2))
    for clock in ("receipt", "venue"):
        timed = load(folder, pauses, clock, "depth")
        report["clocks"][clock] = [compare(timed, fit, score, v, [o], 500) for v in range(3) for o in others[v]]
        report["lead_curves"][clock] = {f"{VENUES[a]} then {VENUES[b]}": lead_curve(timed, score, a, b) for a, b in pairs}
        del timed
    report["lead_curves"]["receipt, quote channels"] = {f"{VENUES[a]} then {VENUES[b]}": lead_curve(stretches, score, a, b) for a, b in pairs}
    report["wall_minus_venue_ms"] = transit(folder, pauses)
    if testing:
        report["each_stretch_alone"] = [[compare([s], *split([s]), v, others[v], 500) for v in range(3)] for s in stretches]
    parts = [(s.venues, t) for s, t in zip(stretches, score) if len(t)]
    report["trading"] = follow_forecast(parts, models, lambda venues, v, t: inputs(venues, v, others[v], t), PLAN, bootstrap)
    report["waiting_orders"] = waiting_orders(parts, PLAN, bootstrap)
    return report


if __name__ == "__main__":
    mode, folder, pauses = sys.argv[1], sys.argv[2], json.loads(Path(sys.argv[3]).read_text())
    assert mode in ("fit", "test")
    path = Path(sys.argv[4]) if len(sys.argv) > 4 else ROOT / "reports" / f"{mode}.json"
    if mode == "test" and path.exists():
        sys.exit(f"{path} exists. The test part is analysed once.")
    result = study(folder, pauses, mode == "test")
    path.parent.mkdir(exist_ok=True)
    part = path.with_suffix(".part")
    part.write_text(json.dumps(result, indent=1) + "\n", encoding="utf-8", newline="\n")
    os.replace(part, path)
    for r in result["main"]:
        print(f'{r["target"]:8} {r["horizon_ms"]:5} ms  own {r["r2_same"]:.4f}  all {r["r2_more"]:.4f}  gain {r["value"]:.4f} [{r["low"]:.4f}, {r["high"]:.4f}]')
