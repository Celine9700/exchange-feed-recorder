import sys
from pathlib import Path

import numpy as np
import pytest

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "research"))

import study
import pauses
from market import MS, S, Stretch, Venue, load
from reference_book import compare as compare_books
from trading import follow_forecast, rest, waiting_orders, walk


def test_reference_book_agrees_on_the_sample():
    count = compare_books(str(ROOT / "fixtures" / "sample.fxr.gz"))
    assert count["books_compared"] >= 3 and count["kraken_checksums"] > 1000
    assert count["binance_quote_compared"] > 100 and count["okx_quote_compared"] > 100
    for key in ("books_different", "kraken_checksum_errors", "binance_quote_different", "okx_quote_different"):
        assert count[key] == 0


def random_venue(seed, seconds=1500, price=50000.0, per_second=6):
    """A made-up venue, only for testing the code."""
    r = np.random.default_rng(seed)
    n = seconds * per_second
    t = np.sort(r.integers(0, seconds * S, n))
    bid = price + np.round(np.cumsum(r.normal(0, 0.3, n)), 1)
    ask = bid + 0.1 * r.integers(1, 4, n)
    size = r.uniform(0.01, 3, (2, n))
    valid = np.ones(n, bool)
    valid[n // 3 : n // 3 + 20] = False
    levels = np.zeros((n, 40), np.float32)
    for k in range(10):
        levels[:, 2 * k], levels[:, 20 + 2 * k] = bid - 0.1 * k, ask + 0.1 * k
        levels[:, 2 * k + 1], levels[:, 21 + 2 * k] = r.uniform(0.01, 3, (2, n))
    m = n // 4
    trade_t, took = np.sort(r.integers(0, seconds * S, m)), r.random(m) < 0.5
    i = np.maximum(np.searchsorted(t, trade_t, side="right") - 1, 0)
    trades = (trade_t, np.where(took, ask[i], bid[i]), r.uniform(0.001, 0.05, m), took)
    return Venue((t, valid, bid, size[0], ask, size[1]), trades, (t, levels))


@pytest.fixture(scope="module")
def market():
    return [random_venue(s) for s in (1, 2, 3)]


def after(venue, when):
    """The same venue with everything after one moment replaced by nonsense."""
    def bend(times, *columns):
        late = times > when
        return [np.where(late, c * 1.7 + 3, c) for c in columns]

    late = venue.trade_t > when
    trades = (venue.trade_t, *bend(venue.trade_t, venue.trade_price, venue.trade_size), venue.buyer_took ^ late)
    levels = np.where((venue.depth_t > when)[:, None], venue.levels * 1.3, venue.levels)
    return Venue((venue.t, venue.valid & ~((venue.t > when) & (venue.t % 7 == 0)), *bend(venue.t, venue.bid, venue.bid_size, venue.ask, venue.ask_size)),
                 trades, (venue.depth_t, levels))


@pytest.mark.parametrize("delay", [0, 20 * MS])
def test_future_data_cannot_change_a_decision(market, delay):
    when = 900 * S
    times = np.arange(100 * S, 1200 * S, 100 * MS)
    before = study.inputs(market, 0, [1, 2], times, delay)
    changed = study.inputs([after(v, when) for v in market], 0, [1, 2], times, delay)
    past = times <= when
    np.testing.assert_array_equal(before[past], changed[past])
    assert not np.array_equal(before[~past], changed[~past], equal_nan=True)


def test_features_match_slow_lookups(market):
    v = market[1]
    for time in (101 * S + 7, 612 * S, 1333 * S + 5 * MS):
        def last(t, when):
            return max(i for i in range(len(t)) if t[i] <= when)

        i, d = last(v.t, time), last(v.depth_t, time)
        mid = (v.bid[i] + v.ask[i]) / 2
        total = v.bid_size[i] + v.ask_size[i]
        weighted = (v.bid[i] * v.ask_size[i] + v.ask[i] * v.bid_size[i]) / total
        deep = [sum(float(v.levels[d, s + 2 * k + 1]) for k in range(10)) for s in (0, 20)]
        expected = [(v.bid_size[i] - v.ask_size[i]) / total, 1e4 * (weighted - mid) / mid, 1e4 * (v.ask[i] - v.bid[i]) / mid,
                    (deep[0] - deep[1]) / sum(deep)]
        for back in (100, 500, 1000, 5000):
            j = last(v.t, time - back * MS)
            expected.append(1e4 * (mid / ((v.bid[j] + v.ask[j]) / 2) - 1))
        flow = sum(q * (1 if b else -1) for t, q, b in zip(v.trade_t, v.trade_size, v.buyer_took) if time - S < t <= time)
        expected.append(np.sign(flow) * abs(flow) ** 0.5)
        np.testing.assert_allclose(v.features(np.array([time]))[0], expected, rtol=1e-5, atol=1e-6)


def test_gap_matches_slow_average(market):
    times = np.arange(100 * S, 110 * S, 100 * MS)
    fast = study.gap(market, 0, 2, times, 5 * MS)
    for k in (0, 57):
        past = [times[k] - 100 * MS * i for i in range(600)]
        raw = [1e4 * (market[2].mid_at(np.array([p - 5 * MS]))[0] / market[0].mid_at(np.array([p]))[0] - 1) for p in past]
        assert fast[k] == pytest.approx(raw[0] - np.nanmean(raw), abs=1e-9)


def test_invalid_quotes_are_left_out(market):
    v = market[0]
    k = len(v.t) // 3
    time = np.array([v.t[k + 5]])
    assert np.isnan(v.mid_at(time)).all() and np.isnan(v.features(time)).all()
    assert np.isnan(study.outcome(v, time - 500 * MS, 500)).all()


def test_ridge_against_the_textbook_equations():
    r = np.random.default_rng(0)
    x = r.normal(size=(5000, 4)) * [1, 5, 0.1, 2] + 3
    y = x @ [1, 0.2, -4, 0] + r.normal(size=5000)
    model = study.Ridge(x, y)
    z = np.clip((x - x.mean(0)) / x.std(0), -5, 5)
    full = np.column_stack([np.ones(5000), z])
    penalty = np.diag([0] + [model.penalty] * 4)
    weights = np.linalg.solve(full.T @ full + penalty, full.T @ y)
    np.testing.assert_allclose(model.predict(x), full @ weights, atol=1e-8)


def test_a_planted_lead_is_found_and_noise_is_not():
    """Venue 0 repeats venue 1's mid 200 ms later. Venue 2 is unrelated."""
    lead, noise = random_venue(5, per_second=20), random_venue(6)
    follow = Venue((lead.t + 200 * MS, lead.valid, lead.bid, lead.bid_size, lead.ask, lead.ask_size),
                   (lead.trade_t, lead.trade_price, lead.trade_size, lead.buyer_took), (lead.depth_t, lead.levels))
    venues = [follow, lead, noise]
    times = np.arange(70 * S, 1400 * S, 100 * MS)
    whole, fit, test = [Stretch(venues, 1500 * S)], [times[:8000]], [times[8600:]]
    assert study.compare(whole, fit, test, 0, [1], 100)["value"] > 0.3
    assert abs(study.compare(whole, fit, test, 0, [2], 100)["value"]) < 0.02
    assert study.lead_curve(whole, [times], 1, 0)["peak_ms"] == 200


def still(bid=(100.0, 2.0), ask=(101.0, 1.0), trades=(), quotes=()):
    """A quiet book at 100 / 101 with chosen trades and quote changes, times in ms."""
    rows = [(0, *bid, *ask), *quotes]
    t = np.array([r[0] * MS for r in rows])
    b, bs, a, asz = (np.array([float(r[k]) for r in rows]) for k in (1, 2, 3, 4))
    levels = np.zeros((1, 40))
    levels[0, :4], levels[0, 20:24] = (*bid, 99.0, 5.0), (*ask, 102.0, 5.0)
    tt = [np.array([x[k] for x in trades], float) for k in range(3)] if trades else [np.empty(0)] * 3
    took = np.array([x[3] for x in trades], bool) if trades else np.empty(0, bool)
    return Venue((t, np.ones(len(t), bool), b, bs, a, asz), ((tt[0] * MS).astype(np.int64), tt[1], tt[2], took), (np.array([0]), levels))


def test_crossing_walks_the_levels():
    v = still()
    assert walk(v, 10 * MS, True, 0.5) == 101
    assert walk(v, 10 * MS, True, 3.0) == pytest.approx((1 * 101 + 2 * 102) / 3)
    assert walk(v, 10 * MS, False, 4.0) == pytest.approx((2 * 100 + 2 * 99) / 4)
    assert walk(v, 10 * MS, True, 7.0) is None
    # Half a second later more is on offer, at worse prices.
    v.depth_t = np.array([0, 500 * MS])
    v.levels = np.vstack([v.levels, v.levels])
    v.levels[1, 22:24] = 103.0, 20.0
    assert walk(v, 10 * MS, True, 7.0) == pytest.approx((1 * 101 + 6 * 103) / 7)


def test_resting_order_queue():
    # Seller-taken trades at our price of 100, where 2.0 are already waiting.
    v = still(trades=[(20, 100, 9, False), (100, 100, 1.5, False), (150, 101, 9, True), (200, 100, 0.7, False), (900, 100, 5, False), (1040, 100, 0.1, False)])
    arguments = (v, 0, 1000 * MS, True, 1.0, 50 * MS)
    fills, left = rest(*arguments, True)  # first in line: the trade before arrival does not count
    assert fills == [(100 * MS, 100, 1.0, False)] and left == 0
    fills, left = rest(*arguments, False)  # 1.5, then 0.5 of 0.7 go to the queue ahead
    assert fills[0] == (200 * MS, 100, pytest.approx(0.2), False)
    assert fills[1] == (900 * MS, 100, pytest.approx(0.8), False) and left == 0
    # A trade while the cancel is travelling still fills. One after that does not.
    late = still(trades=[(1040, 100, 2.3, False), (1060, 100, 9, False)])
    fills, left = rest(late, 0, 1000 * MS, True, 1.0, 50 * MS, False)
    assert fills == [(1040 * MS, 100, pytest.approx(0.3), False)] and left == pytest.approx(0.7)


def test_resting_order_when_the_price_moves():
    through = still(trades=[(100, 99.5, 0.01, False)])  # traded beyond our price: we were filled
    assert rest(through, 0, 1000 * MS, True, 1.0, 50 * MS, False) == ([(100 * MS, 100, 1.0, False)], 0)
    touched = still(quotes=[(300, 99, 1, 100, 1)])  # a seller now shows our price
    assert rest(touched, 0, 1000 * MS, True, 1.0, 50 * MS, True) == ([(300 * MS, 100, 1.0, False)], 0)
    assert rest(touched, 0, 1000 * MS, True, 1.0, 50 * MS, False) == ([], 1.0)
    dropped = still(quotes=[(30, 98, 1, 99, 0.4)])  # moved while the order travelled: it takes 0.4
    fills, left = rest(dropped, 0, 1000 * MS, True, 1.0, 50 * MS, False)
    assert fills == [(50 * MS, 99, 0.4, True)] and left == pytest.approx(0.6)


def test_costs_add_up_by_hand():
    plan = {**study.PLAN, "trading": {**study.PLAN["trading"], "size_btc": 1.0, "fees_bp": {n: {"maker": 10, "taker": 20} for n in ("binance", "okx", "kraken")}}}
    v = still(bid=(100.0, 2.0), ask=(101.0, 1.0))
    rows = waiting_orders([([v] * 3, np.array([0, 90 * S]))], plan, study.bootstrap)
    # Nothing trades, so both ways cross at 101 or 100 around a mid of 100.5.
    buy = 1e4 * (101 / 100.5 - 1) + 20 * 101 / 100.5
    assert rows[0]["orders"] == 1 and rows[0]["filled_resting"] == 0
    assert rows[0]["immediate_bp"]["value"] == pytest.approx(buy) == rows[0]["resting_bp"]["value"]
    assert rows[0]["saving_bp"]["value"] == pytest.approx(0)
    # Buy at 101, sell at 100 a second later.
    class Up:
        def predict(self, x):
            return np.full(len(x), 1e6)
    trades = follow_forecast([([v] * 3, np.array([S, 9 * S]))], {(k, 1000): Up() for k in range(3)}, lambda venues, k, t: np.zeros((len(t), 1)), plan, study.bootstrap)
    assert trades[0]["trades"] == 1
    assert trades[0]["before_fees_bp"]["value"] == pytest.approx(1e4 * (100 / 101 - 1))
    assert trades[0]["after_fees_bp"]["value"] == pytest.approx(1e4 * (100 / 101 - 1) - 40)


def test_bootstrap_and_correction():
    times = np.arange(0, 3600 * S, S)
    flat = study.bootstrap(times, np.full(3600, 2.0), np.full(3600, 4.0))
    assert flat["value"] == flat["low"] == flat["high"] == 0.5 and flat["blocks"] == 12
    results = [{"p": 0.01}, {"p": 0.04}, {"p": 0.03}]
    study.holm(results)
    assert [round(r["p_holm"], 6) for r in results] == [0.03, 0.06, 0.06]


def test_split_over_two_stretches():
    stretches = [Stretch(None, 1000 * S, 0), Stretch(None, 800 * S, 1)]
    everything = np.concatenate([study.decisions(s) for s in stretches])
    fit, score = study.split(stretches)
    assert len(np.concatenate(fit)) == int(0.6 * len(everything))
    assert len(fit[1]) and len(score[0]) == 0 and score[1][0] - fit[1][-1] > 60 * S
    fit, score = study.split(stretches, 0.3)  # the cut is now inside the first stretch
    assert len(fit[1]) == 0 and score[0][0] - fit[0][-1] > 60 * S and len(score[1]) == len(study.decisions(stretches[1]))
    for s, t in zip(stretches, score):
        assert t[-1] + 2 * S <= s.offset + s.length + S
    first, second = study.inner(study.split(stretches)[0])
    assert max(np.concatenate(second)) <= max(np.concatenate(study.split(stretches)[0]))


def test_blocks_never_mix_two_stretches():
    times = np.concatenate([np.arange(0, 600 * S, S), np.arange(0, 600 * S, S) + 1_000_000 * S + 7 * S])
    result = study.bootstrap(times, np.ones(1200))
    assert result["blocks"] == 5  # two in the first, and three in the second because it starts in the middle of one


def message(mono, wall, venue=0, index=0, kind=1, venue_time=0):
    return kind, venue, index, int(mono * S), int(wall * S), int(venue_time * S), 0, b""


def test_sleep_is_found_and_cut_out():
    """Awake for 1000 s, asleep for an hour, awake for another 1000 s. Then a pause no clock here showed."""
    base, rows = 1_800_000_000, []
    for k in range(4 * 2500):
        mono = 50 + k / 4
        wall = base + mono + (3600 if mono >= 1050 else 0)
        hidden = 5 if mono >= 2050 else 0
        rows.append(message(mono, wall, k % 3, k, venue_time=wall - 0.05 + hidden))
        if k == 4000:
            rows += [message(mono, wall, v, k, kind) for v in range(3) for kind in (5, 4)]
    events, _, first, end, _ = pauses.find(rows)
    assert [e["slept_s"] for e in events if "slept_s" in e] == [3600.0]
    assert sum("time jumped against ours" in e["why"] for e in events) == 4  # three later, and one old message right after the sleep
    left = pauses.stretches(events, first, end, first)
    assert [[round(x / S) for x in s] for s in left] == [[50, 990], [1110, 1990], [2110, 2550]]
    rate = pauses.clock_rate(rows, left)
    assert all(r == pytest.approx(1, abs=1e-6) for piece in rate for r in piece.values())


def test_nothing_is_read_across_a_sleep(tmp_path):
    """Two stretches in one export. Prices before the sleep must not reach the second one."""
    rng, rows, depth = np.random.default_rng(0), [], []
    for k in range(6000):
        t, v = k * 100 * MS, k % 3
        price = (50_000 if t < 300 * S else 90_000) * 10**8 + int(rng.integers(0, 50)) * 10**7
        rows.append([t, t + 7, t * 2, v, 1, price, 10**8, price + 10**7, 10**8])
        depth.append([t, t + 7, t * 2, v, 1] + [price, 10**8] * 10 + [price + 10**7, 10**8] * 10)
    np.array(rows).tofile(tmp_path / "quotes.bin"), np.array(depth).tofile(tmp_path / "depth.bin")
    np.array([[r[0], r[1], r[2], r[3], r[5], 10**6, 1, 1] for r in rows]).tofile(tmp_path / "trades.bin")
    found = {"stretches_ns": [[0, 300 * S], [300 * S, 600 * S]], "monotonic_clock_rate": [{"binance": 1.0}, {"binance": 2.0}]}
    first, second = load(tmp_path, found)
    assert max(v.bid.max() for v in first.venues) < 60_000 < 80_000 < min(v.bid.min() for v in second.venues)
    assert second.length == 150 * S  # its clock ran twice too fast
    assert np.isnan(second.venues[0].mid_at(np.array([second.offset - 1]))).all()
    early = study.inputs(second.venues, 0, [1, 2], np.arange(second.offset, second.offset + 3 * S, 100 * MS))
    assert np.isnan(early).any(1).all()  # five seconds of history do not exist yet, and none is borrowed
