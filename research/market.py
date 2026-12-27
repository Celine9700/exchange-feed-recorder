"""Quotes, trades and depth of one session, looked up as they were known at any moment."""
import numpy as np

VENUES = ("binance", "okx", "kraken")
MS = 1_000_000
S = 1_000_000_000
UNIT = 1e8


class Venue:
    """One venue on one clock. Every lookup uses the last record at or before the time asked for."""

    def __init__(self, quotes, trades, depth):
        self.t, self.valid, self.bid, self.bid_size, self.ask, self.ask_size = quotes
        self.mid = np.where(self.valid, (self.bid + self.ask) / 2, np.nan)
        self.trade_t, self.trade_price, self.trade_size, self.buyer_took = trades
        signed = np.where(self.buyer_took, self.trade_size, -self.trade_size)
        self.net = np.concatenate([[0.0], np.cumsum(signed)])
        self.depth_t, self.levels = depth  # levels: price and size of ten bids, then ten asks

    def at(self, times):
        return np.searchsorted(self.t, times, side="right") - 1

    def mid_at(self, times):
        i = self.at(times)
        return np.where(i >= 0, self.mid[np.maximum(i, 0)], np.nan)

    def net_between(self, begin, end):
        a, b = (np.searchsorted(self.trade_t, x, side="right") for x in (begin, end))
        return self.net[b] - self.net[a]

    def depth_at(self, times):
        i = np.searchsorted(self.depth_t, times, side="right") - 1
        if len(self.levels) == 0:
            return np.zeros((len(times), 40)), i >= 0
        return self.levels[np.maximum(i, 0)], i >= 0

    def features(self, times):
        """The nine numbers in the protocol. Not-a-number wherever something needed was missing."""
        i = np.maximum(self.at(times), 0)
        bid, ask, bid_size, ask_size = self.bid[i], self.ask[i], self.bid_size[i], self.ask_size[i]
        mid = self.mid_at(times)
        with np.errstate(divide="ignore", invalid="ignore"):
            share = bid_size / (bid_size + ask_size)
            levels, known = self.depth_at(times)
            deep_bid, deep_ask = levels[:, 1:20:2].sum(1), levels[:, 21:40:2].sum(1)
            deep = np.where(known & (deep_bid + deep_ask > 0), (deep_bid - deep_ask) / (deep_bid + deep_ask), np.nan)
            columns = [2 * share - 1, 1e4 * (share - 0.5) * (ask - bid) / mid, 1e4 * (ask - bid) / mid, deep]
            for back in (100, 500, 1000, 5000):
                columns.append(1e4 * (mid / self.mid_at(times - back * MS) - 1))
        flow = self.net_between(times - S, times)
        columns.append(np.sign(flow) * np.sqrt(np.abs(flow)))
        out = np.column_stack(columns)
        out[np.isnan(mid)] = np.nan
        return out


class Stretch:
    """The three venues during one unbroken stretch, and nothing from outside it. Times start at
    `offset`, far from every other stretch, so blocks of time never mix two of them."""

    def __init__(self, venues, length, number=0):
        self.venues, self.length, self.offset = venues, length, number * 1_000_000 * S


def table(path, columns):
    return np.memmap(path, np.int64, "r").reshape(-1, columns)


def load(folder, pauses, clock="receipt", quotes_from="quotes"):
    """One Stretch per usable period found by pauses.py.

    clock "receipt" uses this computer's monotonic time divided by its measured rate. "venue" uses
    each venue's own times, moved by one constant that is the same for all venues. quotes_from
    "depth" takes best prices from the depth channel, the only one where every venue gives a time."""
    q, t, d = table(f"{folder}/quotes.bin", 9), table(f"{folder}/trades.bin", 8), table(f"{folder}/depth.bin", 45)
    out = []
    for number, ((begin, end), rates) in enumerate(zip(pauses["stretches_ns"], pauses["monotonic_clock_rate"])):
        rate = float(np.median(list(rates.values())))
        inside = {}
        for name, rows in (("q", q), ("t", t), ("d", d)):
            a, b = np.searchsorted(rows[:, 0], [begin, end])
            inside[name] = rows[a:b]
        offset = number * 1_000_000 * S

        def local(rows):
            return np.round((rows[:, 0] - begin) / rate).astype(np.int64) + offset

        timed = inside["d"][(inside["d"][:, 3] == 0) & (inside["d"][:, 2] > 0)]
        shift = int(np.median(timed[:, 2] - local(timed))) if len(timed) else 0

        def order(rows):
            time = local(rows) if clock == "receipt" else rows[:, 2] - shift
            i = np.argsort(time, kind="stable")
            return time[i], i

        venues = []
        for v in range(3):
            rows = inside["d"][inside["d"][:, 3] == v]
            if clock == "venue":
                rows = rows[rows[:, 2] > 0]
            depth_t, i = order(rows)
            levels = (rows[i, 5:] / UNIT).astype(np.float64 if quotes_from == "depth" else np.float32)
            good = rows[i, 4] == 1
            if quotes_from == "depth":
                quotes = (depth_t, good & (levels[:, 1] > 0) & (levels[:, 21] > 0), levels[:, 0], levels[:, 1], levels[:, 20], levels[:, 21])
            else:
                rows = inside["q"][inside["q"][:, 3] == v]
                quote_t, i = order(rows)
                quotes = (quote_t, rows[i, 4] == 1, *(rows[i, c] / UNIT for c in (5, 6, 7, 8)))
            rows = inside["t"][inside["t"][:, 3] == v]
            trade_t, i = order(rows)
            trades = (trade_t, rows[i, 4] / UNIT, rows[i, 5] / UNIT, rows[i, 6] == 1)
            venues.append(Venue(quotes, trades, (depth_t, levels)))
        out.append(Stretch(venues, int((end - begin) / rate), number))
    return out


def transit(folder, pauses):
    """Local wall time minus venue time in the first stretch, in milliseconds. It mixes travel time
    with any error between the two clocks, and nothing here can separate them."""
    begin, end = pauses["stretches_ns"][0]
    out = {}
    for kind, rows in (("depth", table(f"{folder}/depth.bin", 45)), ("quote", table(f"{folder}/quotes.bin", 9))):
        a, b = np.searchsorted(rows[:, 0], [begin, end])
        rows = rows[a:b]
        for v, name in enumerate(VENUES):
            i = np.flatnonzero((rows[:, 3] == v) & (rows[:, 2] > 0))
            if len(i):
                gap = (rows[i, 1] - rows[i, 2]) / 1e6
                out[f"{name} {kind}"] = {k: round(float(np.percentile(gap, p)), 2) for k, p in (("min", 0), ("p1", 1), ("median", 50), ("p99", 99))}
    return out
