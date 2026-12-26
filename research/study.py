"""python research/study.py <fit|test> <export folder> [report]: the study fixed in protocol.json."""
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


def split(venues):
    """Fit and test times, from the first moment all three quotes are valid."""
    begin = max(v.t[np.argmax(v.valid)] for v in venues) + 60 * S
    end = min(v.t[-1] for v in venues)
    cut = begin + int(0.6 * (end - begin))
    return np.arange(begin, cut, STEP), np.arange(cut + 60 * S, end - 2 * S, STEP)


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


def compare(venues, fit_t, test_t, target, others, horizon, delay=0, keep=None, keep_models=None):
    """Error with the venue's own features against error with the other venues added. Without test
    times it scores the last fifth of the fit part, with models that never saw it."""
    if test_t is None:
        cut = int(0.8 * len(fit_t))
        fit_t, test_t = fit_t[:cut], fit_t[cut + 600:]
    own = len(venues[target].features(fit_t[:1])[0])
    parts = []
    for times in (fit_t, test_t):
        x, y = inputs(venues, target, others, times, delay), outcome(venues[target], times, horizon)
        good = np.isfinite(x).all(1) & np.isfinite(y)
        if keep:
            good &= keep(times)
        parts.append((x[good], y[good], times[good], len(times)))
    (x, y, _, _), (u, w, t, asked) = parts
    same, more = Ridge(x[:, :own], y), Ridge(x, y)
    error_same, error_more = (w - same.predict(u[:, :own])) ** 2, (w - more.predict(u)) ** 2
    total = float((w**2).sum())
    result = {"target": VENUES[target], "added": [VENUES[o] for o in others], "horizon_ms": horizon, "delay_ms": delay,
              "fit_rows": len(y), "test_rows": len(w), "test_excluded": asked - len(w), "moved_share": round(float(np.mean(w != 0)), 4),
              "r2_same": 1 - float(error_same.sum()) / total, "r2_more": 1 - float(error_more.sum()) / total,
              "penalties": [same.penalty, more.penalty], **bootstrap(t, error_same - error_more, w**2)}
    if keep_models is not None:
        keep_models[(target, horizon)] = more
    return result


def lead_curve(venues, first, other, begin, end):
    """Correlation between one venue's 100 ms moves and the other's 100 ms moves some time later."""
    step = 10 * MS
    grid = np.arange(begin, end, step)
    moves = []
    for v in (first, other):
        mid = np.log(venues[v].mid_at(grid))
        move = mid[10:] - mid[:-10]
        moves.append(np.nan_to_num(move - np.nanmean(move)))
    a, b = moves
    lags = np.arange(-60, 61)
    values = [float(np.mean(a[max(0, -k):len(a) - max(0, k)] * b[max(0, k):len(b) - max(0, -k)])) for k in lags]
    values = np.array(values) / (a.std() * b.std())
    return {"lag_ms": (lags * 10).tolist(), "correlation": np.round(values, 5).tolist(), "peak_ms": int(lags[np.argmax(values)] * 10)}


def study(folder, testing):
    venues = load(folder)
    fit_t, test_t = split(venues)
    if not testing:
        test_t = None
    others = {v: [o for o in range(3) if o != v] for v in range(3)}
    models = {}

    def run(**extra):
        data = extra.pop("data", venues)
        return [compare(data, fit_t, test_t, v, others[v], h, **extra) for h in extra.pop("horizons", HORIZONS) for v in range(3)]

    report = {"part": "test" if testing else "last fifth of the fit part",
              "session_hours": round((min(v.t[-1] for v in venues) - max(v.t[0] for v in venues)) / S / 3600, 3),
              "hours": {"fit": round(len(fit_t) * STEP / S / 3600, 3), "scored": round((len(test_t) if testing else len(fit_t) // 5) * STEP / S / 3600, 3)}}
    report["main"] = run(keep_models=models)
    primary = [r for r in report["main"] if r["horizon_ms"] == 500]
    holm(primary)
    for r in primary:
        r["useful"] = r["value"] >= USEFUL and r["p_holm"] < 0.05
    report["pairs"] = [compare(venues, fit_t, test_t, v, [o], 500) for v in range(3) for o in others[v]]
    holm(report["pairs"])

    def fresh(times):
        return np.all([times - v.t[np.maximum(v.at(times), 0)] <= S for v in venues], axis=0)

    report["fresh_quotes_only"] = run(keep=fresh)
    report["delayed"] = [r for d in (5, 20, 100) for r in run(delay=d * MS)]
    for r in report["delayed"]:
        r["delay_ms"] //= MS
    scored = test_t if testing else fit_t[int(0.8 * len(fit_t)) + 600:]
    report["clocks"], report["lead_curves"] = {}, {}
    for clock in ("receipt", "venue"):
        other_clock = load(folder, clock, "depth")
        report["clocks"][clock] = [compare(other_clock, fit_t, test_t, v, [o], 500) for v in range(3) for o in others[v]]
        report["lead_curves"][clock] = {f"{VENUES[a]} then {VENUES[b]}": lead_curve(other_clock, a, b, scored[0], scored[-1]) for a, b in ((0, 1), (0, 2), (1, 2))}
        del other_clock
    report["lead_curves"]["receipt, quote channels"] = {f"{VENUES[a]} then {VENUES[b]}": lead_curve(venues, a, b, scored[0], scored[-1]) for a, b in ((0, 1), (0, 2), (1, 2))}
    report["wall_minus_venue_ms"] = transit(folder)
    report["trading"] = follow_forecast(venues, scored, models, lambda v, t: inputs(venues, v, others[v], t), PLAN, bootstrap)
    report["waiting_orders"] = waiting_orders(venues, scored, PLAN, bootstrap)
    return report


if __name__ == "__main__":
    mode, folder = sys.argv[1], sys.argv[2]
    assert mode in ("fit", "test")
    path = Path(sys.argv[3]) if len(sys.argv) > 3 else ROOT / "reports" / f"{mode}.json"
    if mode == "test" and path.exists():
        sys.exit(f"{path} exists. The test part is analysed once.")
    result = study(folder, mode == "test")
    path.parent.mkdir(exist_ok=True)
    part = path.with_suffix(".part")
    part.write_text(json.dumps(result, indent=1) + "\n", encoding="utf-8", newline="\n")
    os.replace(part, path)
    for r in result["main"]:
        print(f'{r["target"]:8} {r["horizon_ms"]:5} ms  own {r["r2_same"]:.4f}  all {r["r2_more"]:.4f}  gain {r["value"]:.4f} [{r["low"]:.4f}, {r["high"]:.4f}]')
