# Recording format, version 1

All integers are little-endian. A file is one header, then records until the end.

| File header | Size |
|---|---|
| `FEEDREC1` | 8 bytes |
| Version, now 1 | u32 |
| Length of the description | u32 |
| Description: JSON with the start times, addresses and instruments | as given |
| CRC32 of the description | u32 |

Each record is a 72-byte header and then its payload.

| Field | Type | Meaning |
|---|---|---|
| magic | u32 | `REC1` |
| crc | u32 | CRC32 of the header after this field, then the payload |
| size | u32 | Payload bytes |
| type | u8 | See below |
| venue | u8 | 0 Binance, 1 OKX, 2 Kraken, 255 none |
| kind | u8 | 1 depth change, 2 book snapshot, 3 best quote, 4 trade, 5 control, 6 unreadable |
| flags | u8 | 1 when a fault was made on purpose |
| connection | u32 | Counts every connection made |
| book_ns | u32 | Receipt to finished book |
| index | u64 | Order in which the book builder handled it |
| mono_ns | i64 | Monotonic clock when the bytes were ready to read |
| wall_ns | i64 | Wall clock at the same moment |
| venue_ns | i64 | The venue's own event time, 0 when it sends none |
| seq_a, seq_b | i64, i64 | Binance `U` and `u`, OKX `prevSeqId` and `seqId`, Kraken's checksum in `seq_b`, first and last id for trades |

| Type | Payload |
|---|---|
| 1 message | One WebSocket text message, exactly as received |
| 2 snapshot | Body of Binance's REST book snapshot |
| 3 metadata | Body of the venue's public instrument description |
| 4 connected, 5 disconnected | TLS version, or the reason |
| 6 dropped | Empty. `seq_a` says how many messages were lost here because the queue was full |
| 7 checkpoint | Text with a hash of every book, written every 10,000 records |
| 8 interval | JSON for one finished period without a usable book, with its reason |
| 9 stop | Empty |

A file that ends in the middle of a record keeps everything before it. After damage, the reader looks for the next record whose checksum holds, and every book is switched off until it can be rebuilt.
