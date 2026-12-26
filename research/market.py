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


def load(folder, clock="receipt", quotes_from="quotes", wall_shift=None):
    """clock "receipt" uses this computer's monotonic time. "venue" uses each venue's own time,
    moved onto the same axis by one constant (wall minus monotonic). quotes_from "depth" takes the
    best prices from the depth channel, the only one where every venue gives a time."""
    q = np.memmap(f"{folder}/quotes.bin", np.int64, "r").reshape(-1, 9)
    t = np.memmap(f"{folder}/trades.bin", np.int64, "r").reshape(-1, 8)
    d = np.memmap(f"{folder}/depth.bin", np.int64, "r").reshape(-1, 45)
    if wall_shift is None:
        wall_shift = int(np.median(q[::1000, 1] - q[::1000, 0]))

    def order(rows):
        time = rows[:, 0] if clock == "receipt" else rows[:, 2] - wall_shift
        i = np.argsort(time, kind="stable")
        return np.asarray(time)[i], i

    out = []
    for v in range(3):
        rows = d[np.flatnonzero(d[:, 3] == v)]
        if clock == "venue":
            rows = rows[rows[:, 2] > 0]
        depth_t, i = order(rows)
        levels = (rows[i, 5:] / UNIT).astype(np.float64 if quotes_from == "depth" else np.float32)
        good = rows[i, 4] == 1
        if quotes_from == "depth":
            quotes = (depth_t, good & (levels[:, 1] > 0) & (levels[:, 21] > 0), levels[:, 0], levels[:, 1], levels[:, 20], levels[:, 21])
        else:
            rows = q[np.flatnonzero(q[:, 3] == v)]
            quote_t, i = order(rows)
            quotes = (quote_t, rows[i, 4] == 1, *(rows[i, c] / UNIT for c in (5, 6, 7, 8)))
        rows = t[np.flatnonzero(t[:, 3] == v)]
        trade_t, i = order(rows)
        trades = (trade_t, rows[i, 4] / UNIT, rows[i, 5] / UNIT, rows[i, 6] == 1)
        out.append(Venue(quotes, trades, (depth_t, levels)))
    return out


def transit(folder):
    """Local wall time minus venue time, in milliseconds. It mixes travel time with any error
    between the two clocks, and nothing here can separate them."""
    d = np.memmap(f"{folder}/depth.bin", np.int64, "r").reshape(-1, 45)
    q = np.memmap(f"{folder}/quotes.bin", np.int64, "r").reshape(-1, 9)
    out = {}
    for v, name in enumerate(VENUES):
        for kind, rows in (("depth", d), ("quote", q)):
            i = np.flatnonzero((rows[:, 3] == v) & (rows[:, 2] > 0))
            if len(i) == 0:
                continue
            gap = (rows[i, 1] - rows[i, 2]) / 1e6
            out[f"{name} {kind}"] = {k: round(float(np.percentile(gap, p)), 2) for k, p in (("min", 0), ("p1", 1), ("median", 50), ("p99", 99))}
    return out
