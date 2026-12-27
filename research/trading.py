"""Two simulations on recorded prices. Nothing here can send an order."""
import numpy as np

from market import MS, S, VENUES


def walk(venue, when, buy, size):
    """Average price of crossing the displayed orders. When they are too few, which happens in the
    fastest moments, try again at each new depth update for one second. None if that fails too."""
    price = walk_once(venue, when, buy, size)
    if price is None:
        a, b = np.searchsorted(venue.depth_t, [when, when + S], side="right")
        for later in venue.depth_t[a:b]:
            price = walk_once(venue, later, buy, size)
            if price is not None:
                break
    return price


def walk_once(venue, when, buy, size):
    """The quote channel gives the best price. The depth channel gives the levels behind it."""
    i = int(venue.at(when))
    if i < 0 or not venue.valid[i]:
        return None
    price, shown = (venue.ask[i], venue.ask_size[i]) if buy else (venue.bid[i], venue.bid_size[i])
    take = min(size, shown)
    left, paid = size - take, take * price
    if left > 1e-12:
        levels, known = venue.depth_at(np.array([when]))
        side = levels[0, 20:40] if buy else levels[0, 0:20]
        for p, q in side.reshape(-1, 2) if known[0] else ():
            if q <= 0 or (p <= price + 1e-6 if buy else p >= price - 1e-6):
                continue
            take = min(left, q)
            left, paid = left - take, paid + take * p
            if left <= 1e-12:
                break
    return paid / size if left <= 1e-12 else None


def follow_forecast(parts, models, make_inputs, plan, bootstrap):
    """`parts` holds (venues, decision times) for each unbroken stretch."""
    rules, horizon = plan["trading"], 1000
    out = []
    for v, name in enumerate(VENUES):
        fee = rules["fees_bp"][name]["taker"]
        ready = []
        for venues, times in parts:
            venue, x = venues[v], make_inputs(venues, v, times)
            good = np.isfinite(x).all(1)
            forecast = np.zeros(len(times))
            forecast[good] = models[(v, horizon)].predict(x[good])
            i = venue.at(times)
            ready.append((venue, times, forecast, 1e4 * (venue.ask[i] - venue.bid[i]) / venue.mid[i]))
        largest = max(float(np.abs(r[2]).max()) for r in ready)
        for cost, fees in (("fees and spread", 2 * fee), ("spread only", 0)):
            for delay in rules["delay_ms"]:
                trades = []
                for venue, times, forecast, spread in ready:
                    free_at = 0
                    for k in np.flatnonzero(np.abs(forecast) > fees + spread):
                        if times[k] < free_at or times[k] > times[-1] - 2 * S:
                            continue
                        buy, enter = forecast[k] > 0, times[k] + delay * MS
                        j = int(venue.at(enter))
                        if not venue.valid[j]:
                            continue
                        price, shown = (venue.ask[j], venue.ask_size[j]) if buy else (venue.bid[j], venue.bid_size[j])
                        size = min(rules["size_btc"], shown)
                        leave = enter + horizon * MS
                        back = walk(venue, leave, not buy, size)
                        if back is None:
                            continue
                        free_at = leave
                        trades.append((times[k], 1e4 * (back / price - 1) * (1 if buy else -1), size))
                row = {"venue": name, "threshold": cost, "delay_ms": delay, "trades": len(trades), "largest_forecast_bp": round(largest, 3)}
                if trades:
                    t, gain, size = (np.array(c) for c in zip(*trades))
                    row |= {"before_fees_bp": bootstrap(t, gain), "after_fees_bp": bootstrap(t, gain - 2 * fee), "average_size_btc": float(size.mean())}
                out.append(row)
    return out


def rest(venue, start, deadline, buy, size, delay, optimistic):
    """One resting order. Returns its fills as (time, price, size, took) and what is left over."""
    i = int(venue.at(start))
    price = venue.bid[i] if buy else venue.ask[i]
    arrive, gone = start + delay, start + deadline + delay
    j = int(venue.at(arrive))
    near = 1e-6
    fills, left = [], size
    if not venue.valid[j]:
        return fills, left
    # The price can have moved while the order travelled, so that it takes instead of waiting.
    opposite, shown = (venue.ask[j], venue.ask_size[j]) if buy else (venue.bid[j], venue.bid_size[j])
    if opposite <= price + near if buy else opposite >= price - near:
        take = min(left, shown)
        fills.append((arrive, opposite, take, True))
        left -= take
    best, ahead = (venue.bid[j], venue.bid_size[j]) if buy else (venue.ask[j], venue.ask_size[j])
    if abs(best - price) > near:  # no longer the best price: look for it in the depth
        ahead = 0.0
        levels, _ = venue.depth_at(np.array([arrive]))
        for p, q in (levels[0, 0:20] if buy else levels[0, 20:40]).reshape(-1, 2):
            if abs(p - price) < 0.005:
                ahead = float(q)
    reached = None
    if optimistic:
        a, b = np.searchsorted(venue.t, [arrive, gone], side="right")
        other = venue.ask[a:b] if buy else venue.bid[a:b]
        hit = np.flatnonzero(venue.valid[a:b] & (other <= price + near if buy else other >= price - near))
        reached = int(venue.t[a + hit[0]]) if len(hit) else None
    a, b = np.searchsorted(venue.trade_t, [arrive, gone], side="right")
    for k in range(a, b):
        if left <= 1e-12 or (reached and venue.trade_t[k] >= reached):
            break
        p, q = venue.trade_price[k], venue.trade_size[k]
        if venue.buyer_took[k] == buy or (p > price + near if buy else p < price - near):
            continue
        if not optimistic and abs(p - price) <= near:
            used = min(ahead, q)
            ahead, q = ahead - used, q - used
        take = left if abs(p - price) > near else min(left, q)
        if take > 0:
            fills.append((int(venue.trade_t[k]), price, take, False))
            left -= take
    if reached and left > 1e-12:
        fills.append((reached, price, left, False))
        left = 0.0
    return fills, left if left > 1e-12 else 0.0


def waiting_orders(parts, plan, bootstrap):
    rules = plan["waiting_orders"]
    size, delay = plan["trading"]["size_btc"], rules["one_way_delay_ms"] * MS
    orders = [(venues, start) for venues, times in parts for start in np.arange(times[0], times[-1] - 60 * S, 30 * S)]
    out = []
    for v in range(3):
        fee = plan["trading"]["fees_bp"][VENUES[v]]
        for deadline in rules["deadline_s"]:
            for queue in ("optimistic", "conservative"):
                rows, moves, skipped = [], [], 0
                for n, (venues, start) in enumerate(orders):
                    venue = venues[v]
                    buy, sign = n % 2 == 0, 1 if n % 2 == 0 else -1
                    mid = float(venue.mid_at(np.array([start]))[0])
                    now = walk(venue, start + delay, buy, size)
                    if not np.isfinite(mid) or now is None:
                        skipped += 1
                        continue
                    fills, left = rest(venue, start, deadline * S, buy, size, delay, queue == "optimistic")
                    end = walk(venue, start + deadline * S + 3 * delay, buy, left) if left else 0.0
                    if end is None:
                        skipped += 1
                        continue

                    def cost(price, quantity, bp):
                        return quantity / size * (sign * 1e4 * (price / mid - 1) + bp * price / mid)

                    resting = sum(cost(p, q, fee["taker"] if took else fee["maker"]) for _, p, q, took in fills)
                    resting += cost(end, left, fee["taker"]) if left else 0.0
                    waited = sum(q for _, _, q, took in fills if not took) / size
                    before_fees = sum(cost(p, q, 0) for _, p, q, _ in fills) + (cost(end, left, 0) if left else 0.0)
                    rows.append((start, cost(now, size, fee["taker"]), resting, waited, cost(now, size, 0), before_fees))
                    for t, _, q, took in fills:
                        if not took:
                            a, b = venue.mid_at(np.array([t, t + 5 * S]))
                            if np.isfinite(a) and np.isfinite(b):
                                moves.append((t, -sign * 1e4 * (b / a - 1), q / size))
                if not rows:
                    continue
                t, immediate, resting, filled, immediate_raw, resting_raw = (np.array(c) for c in zip(*rows))
                row = {"venue": VENUES[v], "deadline_s": deadline, "queue": queue, "orders": len(rows), "skipped": skipped,
                       "filled_resting": float(filled.mean()), "fully_filled": float(np.mean(filled > 1 - 1e-9)),
                       "partly_filled": float(np.mean((filled > 1e-9) & (filled < 1 - 1e-9))),
                       "immediate_bp": bootstrap(t, immediate), "resting_bp": bootstrap(t, resting),
                       "saving_bp": bootstrap(t, immediate - resting), "saving_before_fees_bp": bootstrap(t, immediate_raw - resting_raw)}
                if moves:
                    order = np.argsort([m[0] for m in moves])
                    mt, mv, mq = (np.array(c)[order] for c in zip(*moves))
                    row["move_against_5s_bp"] = bootstrap(mt, mv * mq, mq)
                out.append(row)
    return out
