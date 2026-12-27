# Defects I found while checking this project

| What was wrong | How it showed up | Test that covers it now | Fix |
|---|---|---|---|
| **The recorder did not notice that the laptop slept.** Its clock stops during sleep, so its timers saw nothing. After waking, a book from before the sleep stayed marked valid for up to 5.5 seconds, and before that through up to 30 seconds of silence. Two shorter pauses broke no connection at all, and messages from before them were handled as new. | The long recording. I compared wall time with the monotonic clock afterwards. | `sleeping` in `tests/unit_tests.cpp` uses the clock readings from that night. A case in `tests/network_tests.cpp` moves the clock an hour ahead while bytes are waiting, and they must not reach the books. | Compare the two clocks on every turn of the network loop. After a jump of over a second, drop everything waiting and reconnect. Three seconds of silence now do the same. `CLOCK_BOOTTIME` would not have helped, because inside WSL it stops too. |
| **The study assumed one unbroken session.** A forecast could have used a price from before the sleep and one from after it. | The same recording, before any price from after the sleep was analysed. | `test_nothing_is_read_across_a_sleep`, `test_sleep_is_found_and_cut_out`, `test_blocks_never_mix_two_stretches` | Find the sleeps from times alone, cut out a minute on each side, and load each stretch on its own. |
| **An address that cannot be reached cost a full retry.** OKX's name also gives IPv6 addresses, which this computer has no route to. Each one tried added a waiting period to the outage. | A live run with connections cut on purpose. | None. My offline tests have only one address to try, so this rests on the later live run. | Go straight on to the next address. |
| **The benchmark called a rate sustained while a queue was building up.** At 500,000 messages a second nothing was dropped, but the median message already waited 5 ms. | Reading the first results. | None, it is a rule inside `tests/bench.py`. | A rate now counts only if 99% of messages are in the book within 5 ms. |
| **My cross-check of two channels skipped most updates.** It compared the depth book with the separate best-price channel only when both had the same number, about one time in six. | The count of skipped comparisons. | `test_reference_book_agrees_on_the_sample` requires a minimum number of comparisons. | Wait for the next quote, then compare. |

One mistake was in a test and not in the program. It read two frames in an order that C++ does not promise.

## Known weak spots

- Binance and OKX publish no checksum that works, so a changed digit inside a valid message would go unnoticed. OKX's field is still there, but is always zero. Encryption protects messages on the way.
- Kraken's checksum covers ten levels a side. A lost message that changed only deeper levels can go unseen. The program never loses one silently, but the checksum alone would not prove it.
- A pause that shows on no local clock is found only afterwards, by comparing with the venues' times.
