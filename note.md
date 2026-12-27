# Research note: who moves first?

26 December 2026

## Question

Does the price on one exchange help forecast the next move on another, using only what my computer had already received? And if so, is it worth anything after costs?

## Data

I recorded the bitcoin against USDT spot market on Binance, OKX and Kraken with my own program. For Binance and OKX I used the channel that sends each new best price. Kraken has no such channel in my setup, so I took the top of its book.

The recording began at 00:27 UTC on 26 December, which was still the evening of the 25th for me. I planned five hours without a break and did not get them.

| | Start, UTC | Usable |
|---|---|---:|
| Evening stretch | 26 December, 00:27 | 2.61 h |
| Laptop asleep, with five short wake-ups | 26 December, 03:05 | none |
| Afternoon stretch | 26 December, 18:15 | 2.29 h |

The sleeps were found by comparing three clocks, without looking at prices. Wall time jumped ahead of the program's own clock by up to seven hours. Two shorter pauses broke no connection. One of them showed only in the exchanges' timestamps. I removed every such moment with a minute on each side.

I wrote the plan while the recording was running and before analysing a price in it. I then tried the code on the first 15 minutes and saw those results. The changes after the sleep came next, and one change to the simulation after the fit part. All are dated in [protocol.json](protocol.json). The test part ran once.

## Method

Every 100 ms, each exchange is described by nine numbers. They cover the sizes waiting on each side, the spread, price moves over the past 0.1 to 5 seconds, and who has been trading. A second model also gets those numbers from the other two exchanges, and how far their prices sit from the usual gap. Both are ridge regressions, a plain linear forecast that is discouraged from leaning too hard on any input.

The main measure is the drop in squared error at 500 ms, as a share of the total squared move. I had said in advance that one percentage point would be useful. Intervals come from redrawing whole five-minute blocks. There were 23 of them, which is few. The p-values are corrected for testing three exchanges.

Each stretch is loaded by itself, so no forecast, outcome or order can reach across a sleep. A test changes all later data and confirms that earlier decisions stay the same.

## Results

**The main test did not pass.** Kraken gained 10.8 points, with an interval from −2.3 to 19.2 and a corrected p-value of 0.15. Binance lost 0.4 and OKX lost 1.4.

The picture is lopsided, though. All the hints point the same way, with Kraken following the other two:

- At 100 ms Kraken gained 9.4 points, with an interval from 3.0 to 13.6. This was a secondary horizon.
- Inside each stretch alone it gained 14.6 and 13.8 points. That suggests the relation exists at both times of day, but that a model from the evening did not carry over well to the afternoon.
- Keeping only moments when all three prices had just changed gave 14.3 points, from 1.6 to 21.9.

I chose none of these as the main test, so they are reasons to record more and not proof.

**Which clock you use changes the answer.** This figure uses the same prices twice.

![Kraken against Binance on two clocks](figures/two-clocks.png)

By arrival, Kraken's moves come about 140 ms after Binance's. By the exchanges' own timestamps it is about 40 ms. The gap mixes the trip to my computer, differences between their clocks, and the point at which each one stamps a message. I cannot separate those from here. Only the arrival clock says what I could have acted on.

**Nothing survives fees.** The largest forecast in the test was 1.6 hundredths of a percent on Binance, 3.6 on OKX and 4.3 on Kraken. A round trip costs 20, 20 and 160 in fees. The rule never traded.

I also ran it as if fees did not exist, acting 50 ms after each decision. Binance made 0.06 per trade (0.05 to 0.08) and OKX 0.04 (0.03 to 0.05). Kraken lost 0.39 (0.21 to 0.58).

## Waiting orders, simulated

I sent one pretend order every 30 seconds on each exchange, 227 on each. Immediate orders took the displayed prices after 50 ms. Waiting orders joined the best price, were cancelled at a deadline, and took what was left.

| 30-second deadline | Filled while waiting | Saving before fees | Saving with fees |
|---|---:|---:|---:|
| Binance, first in line | 80% | −0.51 | −0.51 |
| Binance, last in line | 54% | −0.88 | −0.88 |
| OKX, first in line | 74% | −0.57 | 0.91 |
| OKX, last in line | 59% | −0.87 | 0.32 |
| Kraken, first in line | 36% | −0.36 | 13.93 |
| Kraken, last in line | 10% | −0.38 | 3.68 |

Savings are in hundredths of a percent. In all six cases the price moved further against the order in the five seconds after a fill, by 0.3 to 0.9. The five-second deadline gives the same picture and is in [reports/test.json](reports/test.json).

Waiting is cheaper only where the fee for it is lower. The true place in the queue lies somewhere between my two guesses, and the displayed sizes cannot say where.

## What could be wrong

- **Too little data.** One evening and one afternoon at Christmas. Trading was probably unusual.
- **The split follows the interruption.** The model saw 18 minutes of the afternoon before being tested on the rest.
- **A damaged clock.** After the sleep my computer's clock ran 1.6% fast, rising to 2.9%. The plan says 1.5%, which was what I had measured before the recording ended. One correction for the whole stretch leaves horizons off by about 1%. The order of arrival is not affected.
- **Binance's quotes carry no time.** The comparison of clocks therefore uses its depth channel, which is sent every 100 ms.
- **Kraken pays for my choice.** Its best price comes from the book, and the others from faster channels.
- **Hidden pauses.** A pause much shorter than a second could still be in the data.

I computed the three main numbers a second time with other tools (Polars and scikit-learn), starting from the same inputs. They matched to twelve decimals. That script is not in the repository.

## Decision

I would not trade on this. I would keep the recorder, now that it notices a sleep, and repeat the same test on several ordinary weekdays from a computer that stays awake. The question for that test is already clear: does Kraken follow at 500 ms? Even if it does, the answer matters for deciding when to place an order I already want, and not as a strategy of its own.

Celine Sana
