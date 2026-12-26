# Does one exchange's bitcoin price lead another's?

Bitcoin trades on many exchanges at once. If one moves first, a trader could watch it and act on the others. But a price only helps if it reaches my computer in time. So I wrote a recorder in C++ that listens to Binance, OKX and Kraken, notes when each message arrived, and rebuilds all three order books.

**I could not prove a lead.** Adding the other two exchanges explained 10.8 percentage points more of Kraken's next half-second move. The 95% interval runs from −2.3 to 19.2, so it could be nothing. For Binance and OKX it did not help at all.

**Even a real lead would not pay.** The largest forecast was 4.3 hundredths of a percent. Buying and selling costs at least 20 in fees on Binance and OKX and 160 on Kraken, so the rule never traded.

> **The recording was interrupted.** My laptop slept overnight. I have 2.6 hours from the evening of 25 December 2026 and 2.3 hours from the next afternoon, 4.9 usable hours in all. I found the sleeps from the clocks alone and [changed the plan](protocol.json) before running the test. I had already tried the code on the first 15 minutes, which are not in the test. The recorder had not noticed the sleeps, which was [a real defect](review.md). It does now.

![Extra share of the next move explained by each other exchange](figures/who-leads.png)

## Results

The models learned from the first 60% of the usable time and were tested once on the last 40%, 1.9 hours of the afternoon. The table shows how much of the next 500 ms price move each one explained.

| Forecast for | Its own data | All three | Gain in points | 95% interval | Corrected p |
|---|---:|---:|---:|---:|---:|
| Binance | 3.1% | 2.7% | −0.4 | −2.1 to 0.6 | 1.00 |
| OKX | 1.0% | −0.3% | −1.4 | −3.7 to 0.8 | 1.00 |
| Kraken | 1.3% | 12.1% | 10.8 | −2.3 to 19.2 | 0.15 |

- **Two times of day.** Trained and tested inside each stretch alone, the gain for Kraken was 14.6 points in the evening and 13.8 in the afternoon. This describes the two stretches and is not a second test. It does suggest that a longer recording is worth making.
- **Delays.** With the other exchanges' data held back 5, 20 and 100 ms, Kraken's gain went from 10.8 to 10.4, 8.3 and 3.4.
- **Clocks matter.** Moves on Kraken look 140 ms later than on Binance by arrival time, and 40 ms later by the exchanges' own timestamps. The [note](note.md) shows both curves.

## Waiting instead of crossing

This part is **simulated**. An order for 0.01 bitcoin either takes the displayed price or waits up to 30 seconds and then takes what is left. I do not know my place in the queue, so I tried first in line and last in line. The table shows the saving from waiting, in hundredths of a percent, fees included.

| | First in line | Last in line |
|---|---:|---:|
| Binance | −0.51 (−0.71 to −0.34) | −0.88 (−1.10 to −0.67) |
| OKX | 0.91 (0.65 to 1.15) | 0.32 (−0.02 to 0.65) |
| Kraken | 13.93 (12.37 to 15.49) | 3.68 (2.41 to 4.96) |

Before fees, waiting lost on all three. Prices also tended to move against the order after it filled. The savings come only from lower fees for waiting orders.

## How it works

~~~text
 Binance ─┐                                                              ┌─> recording
 OKX ─────┼─> network thread ──> queue ──> book thread ──> queue ──> disk thread
 Kraken ──┘   TLS, WebSocket     16 MB     check, rebuild                │
                    ^                          │                         v
                    └── ask for a snapshot ────┘                 replay, tests, study
~~~

- Every message is saved exactly as received, with [its times and a checksum](FORMAT.md).
- A book is switched off after a gap, a bad checksum, crossed prices, a lost connection, a full queue or a sleep. It comes back only from a new snapshot, and each such period is logged.
- If the queue fills up, the loss is counted and that book is switched off. In this recording nothing was lost.

**The program cannot place orders.** It only reads public data.

## Speed

Measured on an Intel i7-1370P laptop with Linux inside Windows (WSL2). Median of seven runs on 600,000 recorded messages, with nothing else running:

| Work on one message, already in memory | Median | 99% | 99.9% | Messages per second |
|---|---:|---:|---:|---:|
| Before the optimization | 476 ns | 7.2 µs | 32 µs | 1.06 million |
| After | 434 ns | 6.7 µs | 31 µs | 1.20 million |

A profile showed a fifth of the time going into Kraken's checksum. It covers the ten best prices, and most changes are further down, so I now reuse the last one when I can. A Kraken message went from 1,096 to 757 ns.

| Live, evening stretch | |
|---|---:|
| From arrival at the program to finished book, median | 197 µs |
| 99% and 99.9% | 647 µs and 1.0 ms |
| Memory | 60 MB |
| Back to a valid book after I cut a connection, median by exchange | 1.4 to 1.6 s |
| Highest rate through the queue with 99% of messages done within 5 ms | 500,000 per second |
| Busiest second in the recording | 4,801 messages |

Live is much slower than replay because the threads sleep between messages. [Waking up, reading and decrypting](reports/live-delay-steps.json) take most of the time, and the book about 2 µs. Other work was running during the evening. These numbers leave out the trip from the exchange.

## Run it

On Linux with g++ 13 or newer, CMake and OpenSSL 3:

~~~sh
cmake -S . -B build
cmake --build build
ctest --test-dir build
build/record data/session.fxr --seconds 18000
~~~

Then check it, export it and study it:

~~~sh
build/replay verify data/session.fxr
python3 research/pauses.py data/session.fxr
mkdir -p data/session
build/replay export data/session.fxr data/session
pip install -r requirements.txt
python -m pytest -q
python research/study.py fit data/session reports/pauses.json data/fit.json
python research/study.py test data/session reports/pauses.json data/test.json
sh bench.sh build data/session.fxr
~~~

The full recording is 1.2 GB and stays on my computer. A 45-second sample is in `fixtures/`.

## How it is checked

- Replaying all 4.2 million records gave the same three books at all 421 checkpoints.
- A separate version in Python rebuilt the books from the same recording. It agreed at every checkpoint, on 1.6 million Kraken checksums, and with 335,386 best prices sent on another channel.
- I damaged recorded messages on purpose, in eight ways. No repeated, reordered, lost, late or cut message left a wrong price in the best ten levels of a book marked valid. A changed digit can, because Binance and OKX publish no working checksum.
- Kraken's checksum covers only ten levels a side. When I removed a message, half the time it noticed nothing, and deeper levels stayed wrong.
- The tests run under tools that look for memory errors and thread races.

## Limits

- **This is one recording, in one place, over one holiday night and afternoon.** It says nothing general about these exchanges.
- **It is two pieces, not one session.** The models learned mostly from the evening and were tested only on the afternoon.
- After the sleep my computer's clock ran 1.6% to 2.9% fast. I corrected each stretch by its average, so a 500 ms horizon can be off by about 1%.
- The arrival order is only true for my computer. Someone closer to one exchange would see another order.
- Fees are the public rates for small traders in December 2026. I assumed OKX's standard group for this pair.
- In the simulations nobody reacts to my orders.

[Research note](note.md) · [Plan and changes](protocol.json) · [Defects found](review.md)

## License

Copyright 2026 Celine Sana. The [Apache License 2.0](LICENSE) covers the original source code, tests and build scripts, subject to the exclusions below. See [NOTICE](NOTICE) for attribution.

The Apache license excludes documentation, reports, figures, data and third-party material. Third-party materials remain subject to their own terms.

Celine Sana
