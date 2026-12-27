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

## Development history

The [original commits](https://github.com/Celine9700/exchange-feed-recorder/commits/1a83426046925ede3ae4ecb88719eebfb92f3ef9) record the December 2026 study. The [step-by-step history](https://github.com/Celine9700/exchange-feed-recorder/commits/f4d1fccf56421892d6b1fe88981728504c35262e) reconstructs the order books, feed recorder and replay checks from that work. The dates in this sequence are illustrative.

<details>
<summary>Browse all 33 changes by date</summary>

| Illustrative date | Change |
| --- | --- |
| [2025-08-18](https://github.com/Celine9700/exchange-feed-recorder/commit/5a9f587d3e3c68ae645f0200d6fadb28e5c310c7) | Parse prices and sizes as fixed-point integers |
| [2025-08-20](https://github.com/Celine9700/exchange-feed-recorder/commit/71e8416b8aa8a35169a89dfb6d036d5bb7295320) | Read UTC timestamps down to the nanosecond |
| [2025-08-24](https://github.com/Celine9700/exchange-feed-recorder/commit/167444e51b63e6e87989630b090338d3ff6162dd) | Let CRC32 pick up where the last chunk left off |
| [2025-08-29](https://github.com/Celine9700/exchange-feed-recorder/commit/c1e38c1e20744cc6ec382726f571e8637e4756fb) | Keep JSON numbers as slices of the original text |
| [2025-09-02](https://github.com/Celine9700/exchange-feed-recorder/commit/680afa877b6adf40c8b0d33fe7380d9b3680ab1c) | Sort each side of the book with the best price first |
| [2025-09-05](https://github.com/Celine9700/exchange-feed-recorder/commit/4ef52497f3e32487f9d55ac3783052f11b9f7a07) | Keep the trailing zeros in Kraken's checksum |
| [2025-09-09](https://github.com/Celine9700/exchange-feed-recorder/commit/910cbb19c1072766b34c9a1bc3e2871bb500bdc1) | Save raw feed messages with a 72-byte header |
| [2025-09-13](https://github.com/Celine9700/exchange-feed-recorder/commit/9251fed82a454c2c5849ace4f576dbcfcc10204a) | Resume reading at the next good record after a bad CRC |
| [2025-09-14](https://github.com/Celine9700/exchange-feed-recorder/commit/6a53329932a578b9eead74ab4d4c69018047a9dd) | Test every way to cut the recording short |
| [2025-09-19](https://github.com/Celine9700/exchange-feed-recorder/commit/532ecc5f4a4d0e4332af611947e9f5ea5f56f51b) | Give each message as many ring slots as it needs |
| [2025-09-24](https://github.com/Celine9700/exchange-feed-recorder/commit/81ae844b9813b6b5b85a69791d1043867ca9e084) | Wake the reader when a message lands in the ring |
| [2025-10-01](https://github.com/Celine9700/exchange-feed-recorder/commit/694ec0d6b5c4f2afca4917a0503615c697d84757) | Verify the server's reply to the WebSocket upgrade |
| [2025-10-03](https://github.com/Celine9700/exchange-feed-recorder/commit/1507903d3752c34e5801917b6c9555a250c4ce1c) | Mask client frames and check the payload length boundaries |
| [2025-10-07](https://github.com/Celine9700/exchange-feed-recorder/commit/a93c42ae9730a5e8966e38275b01dba6b500c813) | Let a ping interrupt a fragmented message |
| [2025-10-08](https://github.com/Celine9700/exchange-feed-recorder/commit/ebe29e280f07c35cc70ce85125622d052672fe6d) | Check which close code each broken frame deserves |
| [2025-10-17](https://github.com/Celine9700/exchange-feed-recorder/commit/c0613b5a2281e9c05a4e1026d262345351f8cd8c) | Buffer Binance updates while the snapshot is on its way |
| [2025-10-22](https://github.com/Celine9700/exchange-feed-recorder/commit/040a6ffc9dd4c9aa2bced2f09e7e053e19d01715) | Handle OKX sequence numbers that go backwards after a reset |
| [2025-10-27](https://github.com/Celine9700/exchange-feed-recorder/commit/b81bd1f09dc452b032e4d56715ec60cc65227823) | Reject Kraken book updates that fail the checksum |
| [2025-10-30](https://github.com/Celine9700/exchange-feed-recorder/commit/7d35594637644e8418ee0c18140e08f3b381cf7e) | Reuse Kraken's checksum for changes below the top ten |
| [2025-11-08](https://github.com/Celine9700/exchange-feed-recorder/commit/e80401d04abf1fe5b087b89efddfa070cb677660) | Watch all three TLS feeds in one epoll loop |
| [2025-11-14](https://github.com/Celine9700/exchange-feed-recorder/commit/061610fc9fdbe6252ac39427eb363a1a2add0d0d) | Exercise reconnects and bad certificates on localhost |
| [2025-11-19](https://github.com/Celine9700/exchange-feed-recorder/commit/34beb8f75780b9fe92db0c6f405f6935fdbeec10) | Send book checkpoints and gaps to the disk writer |
| [2025-11-25](https://github.com/Celine9700/exchange-feed-recorder/commit/4796d32765212d7ba32c42ebc558986d683d87a2) | Start all three feeds from the record command |
| [2025-11-27](https://github.com/Celine9700/exchange-feed-recorder/commit/9f8cad2f89fc40a7f5f32599b04d44d3a56d9b58) | Spell out the recording format byte by byte |
| [2025-12-04](https://github.com/Celine9700/exchange-feed-recorder/commit/f3201a2458ae5e478fd4a1199d53ce6e626be64f) | Replay the feed and flag the first checkpoint mismatch |
| [2025-12-09](https://github.com/Celine9700/exchange-feed-recorder/commit/07ecbb0a2e9485d26e377e19fbeb901c2a0f8920) | Break down live processing times by message type |
| [2026-01-12](https://github.com/Celine9700/exchange-feed-recorder/commit/72d6f6ffbb28c8d77172872180994f754e4bffb0) | Time replay with the messages already in memory |
| [2026-01-16](https://github.com/Celine9700/exchange-feed-recorder/commit/8b46063c776b1acaaad30e5ee1613718ae089837) | Measure backlog by replaying messages at a fixed rate |
| [2026-01-21](https://github.com/Celine9700/exchange-feed-recorder/commit/96b3d8616e5a242287d8c3103cc8920d89f66d74) | Alternate benchmark runs and compare the final books |
| [2026-01-29](https://github.com/Celine9700/exchange-feed-recorder/commit/481c8f476d8dfaf3171b96b870173bb1a6b37062) | Read plain and gzipped recordings in Python and verify the CRCs |
| [2026-02-04](https://github.com/Celine9700/exchange-feed-recorder/commit/0981a7e61dbcb165b3eb61e59090480aabc5911f) | Cross-check the C++ books with a Python implementation |
| [2026-02-12](https://github.com/Celine9700/exchange-feed-recorder/commit/f932047763eb3dadb9e8f7383c9ac5b36e7d3e75) | Turn a clean book back into an exchange snapshot |
| [2026-02-19](https://github.com/Celine9700/exchange-feed-recorder/commit/f4d1fccf56421892d6b1fe88981728504c35262e) | Inject eight kinds of feed trouble and time the recovery |

</details>

## License

Copyright 2026 Celine Sana. The [Apache License 2.0](LICENSE) covers the original source code, tests and build scripts, subject to the exclusions below. See [NOTICE](NOTICE) for attribution.

The Apache license excludes documentation, reports, figures, data and third-party material. Third-party materials remain subject to their own terms.

Celine Sana
