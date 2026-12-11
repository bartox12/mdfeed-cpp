# Design

What each part does, why it is built this way, and what was rejected. Numbers come from `results/`
(`book_stats_BTCUSDT_2026-11-01.json` for the data, the other files for performance).

## 1. The data decides the order book

One day of Binance BTCUSDT perpetual futures (2026-11-01), 79,438,130 price-level updates. Each update says
"the total size at this price on this side is now q" (q = 0 removes the level). Measured by
`tools/book_stats.py`, which replays the day once:

| Fact | Value | Consequence |
|------|-------|-------------|
| Price range of the updates | 556.8 to 4,529,764 USDT (45 million ticks of 0.1) | an array over the whole range would be 45 M slots per side |
| Updates within 10 ticks (1 USDT) of their side's best price | 4.8% | the book is not "a few levels around the mid" |
| Updates 10,000 to 100,000 USDT away from the best price | 16.9% | ... it is deep: Binance streams changes to far levels too |
| Updates 1,000,000 ticks (100,000 USDT) or more away from the best price | 0.0004% | ... but almost never further than that |
| Updates outside a window of 2^21 ticks around the first price | 273 (0.0003%) | such a window holds everything else |
| Levels per side | up to 23,722 bids and 18,155 asks | a sorted container would hold ~20,000 elements |
| Best level emptied | 115,672 times | finding the next level must be fast ... |
| Distance to the next level then | 1-9 ticks in 96.2% of cases, at most 1,210 ticks | ... and occasionally crosses many empty prices |

Distance of an update from its side's best price, in ticks:

| 0 | 1-9 | 10-99 | 100-999 | 1,000-9,999 | 10,000-99,999 | 100,000-999,999 | >= 1,000,000 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 2.83% | 1.96% | 18.96% | 27.95% | 22.65% | 8.76% | 16.90% | 0.0004% |

## 2. Order book structure

### Options

| Structure | Update | Best price | Next level after the best empties | Memory, cache |
|-----------|--------|-----------|-----------------------------------|---------------|
| `std::map<Price, Qty>` (red-black tree) | O(log n), ~15 pointer hops for 20,000 levels | O(1) (begin) | O(1) | one heap node per level, scattered: a cache miss per hop |
| sorted `std::vector<Level>` | O(log n) search + O(n) shift for insert/erase | O(1) | O(1) | compact, but an insert far from the end moves thousands of elements |
| hash map price -> qty | O(1) average | needs a separate structure | needs a separate structure | no order at all |
| flat array over the whole price range (lob-microstructure-research) | O(1), one write | O(1) | linear scan over empty prices | 45 M slots x 8 B x 2 sides = 725 MB for this day |
| **array over a window + bitmap + small sorted vector (chosen)** | **O(1), one write (+ one bit)** | **O(1)** | **one 64-bit word per 64 prices** | **16 MB + 256 KB per side** |

### The chosen structure (`include/mdfeed/order_book.hpp`, `src/order_book.cpp`)

Each side (`BookSide`) has:

- `qty_`: `std::vector<Qty>` with `window_ticks` = 2^21 slots; `qty_[i]` is the size at price `base_ + i`.
  The window is placed around the first price the side sees. 2^21 ticks = 209,715 USDT, so every price
  within about +-105,000 USDT of the first price is a direct array index. On this day that is all but 273
  updates.
- `bits_`: one bit per slot (`bits_[i / 64]`, bit `i % 64`) set when the level is non-empty. When the best level
  empties, the next one is the nearest set bit: `occupied_below` / `occupied_above` mask the current word and
  then step one 64-bit word at a time, and `std::countl_zero` / `std::countr_zero` (one CPU instruction each)
  give the position inside a word. The worst gap of the day, 1,210 ticks, is about 19 words; a scan over the
  `qty_` array would read 1,210 slots (9.7 KB).
- `best_`: index of the best non-empty level in the window, updated on every write. Reading the best price is
  O(1).
- `far_`: a `std::vector<Level>` sorted by price for the rare levels outside the window (21 at the end of the
  day), with capacity reserved up front.
- `count_`: number of non-empty levels.

**Re-centering.** If the best price comes within 1/8 of the window from either edge (`margin_`), the window
is moved so the best price is in the middle: all levels are copied out, the window is cleared and placed
again, and the levels are stored back (those that now fall outside go to `far_`). The same happens when a
far level becomes the best one. This is O(levels) but did not happen once on this day
(`window_recenters: 0`); the unit tests force it with windows of 64 and 256 ticks.

**Iteration.** `for_each` walks levels from the best outwards: far levels beyond the window first (for bids,
those above it), then the window via the bitmap, then the far levels on the other side. `top(n)` and the
snapshot use it.

**Memory and cache.** 2^21 x 8 bytes = 16 MB per side, plus 256 KB of bitmap. Updates cluster around the
current prices, so the touched part of `qty_` and the bitmap words stay in cache; the whole bitmap is
256 KB per side, small enough to stay in the CPU's caches. Measured: 4.0 ns per update on average for the whole day.

**Integers only.** Prices are `int64_t` ticks and sizes are lots (`qty` is `uint32_t` in the record, the
largest level of the day being 987,574 lots). `0.1 + 0.2 != 0.3` in floating point, so a `double` price
could not be an exact array index or map key. `tools/convert.py` checks that every price and size is a whole
number of ticks and lots (largest rounding error: 1.9e-9 ticks).

**No allocation in the hot path.** Every vector gets its full size in the constructor; `set()` is `noexcept`
and only writes into existing memory (`far_` can only grow past its reserved 4,096 levels, never on this day).
`src/alloc_counter.cpp` replaces the global `operator new` with a counting version for the tests and the
benchmark: `heap_allocations_in_replay_loop: 0` over the whole day.

### Exchange rules (`OrderBook::apply`)

Rows flagged as snapshot rows replace the book: the first snapshot row after normal updates clears both
sides, the following snapshot rows fill it. Normal updates before the first snapshot cannot be placed and
are counted as skipped (none on this day: the file starts with a 2,007-row snapshot). The book therefore has
two bits of state besides the levels, `started_` and `in_snapshot_`; they are part of `state_flags()`, of the
hash and of every snapshot. Without `in_snapshot_`, a handler that loads a snapshot taken in the middle of an
exchange snapshot would wrongly start a new book at the next snapshot row (test
`SnapshotTakenInsideAnExchangeSnapshotContinuesIt`).

## 3. Wire formats (`include/mdfeed/message.hpp`)

| Record | Size | Fields |
|--------|-----:|--------|
| `BookUpdate` | 32 B | seq (u64), exchange timestamp in µs (i64), price in ticks (i64), qty in lots (u32), side (u8), flags (u8: snapshot row, end of event), 2 reserved bytes |
| `FileHeader` | 64 B | magic `MDFBOOK1`, version, record size, count, tick and lot size (x 1e-9), symbol |
| `PacketHeader` | 16 B | magic `MDF1`, count, flags (end of session), first seq |
| `SnapshotHeader` | 32 B | magic, book flags, seq, number of bid and ask levels; then 16-byte `WireLevel`s, best first |

- **Fixed size, little-endian, no pointers**: a record is copied from a file or a network buffer with
  `std::memcpy` (`load<T>` / `store<T>`), which is also the way to avoid undefined behaviour from
  `reinterpret_cast` on a byte buffer. `static_assert`s pin every size and offset; `tools/mdformat.py` mirrors
  the layout and a Python test checks the offsets.
- **32 bytes** = two records per 64-byte cache line.
- **45 updates per packet**: 16 + 45 x 32 = 1,456 bytes, within 1,472 = 1,500-byte Ethernet MTU - 20 (IPv4) -
  8 (UDP), so a packet is never split into IP fragments (losing one fragment loses the whole datagram).
- **Sequence numbers** count updates, not packets: the handler knows exactly which updates are missing, and
  a packet carries `first_seq` plus consecutive numbers.
- **Heartbeats** are packets with zero updates: "the next update will have seq = first_seq". Without them a
  subscriber cannot notice that the *last* packets were lost, since no later packet reveals the gap. The
  end-of-session heartbeat (sent 5 times, because UDP may lose it) tells the handler it can stop.
- **Nothing from the network is trusted**: `decode_packet` checks the magic, the exact length, the count,
  consecutive sequence numbers and the side values before anything is used (tests in `test_message.cpp`).

## 4. Feed handler (`include/mdfeed/feed_handler.hpp`, `src/feed_handler.cpp`)

```
            in-order message: apply
             +------+
             v      |
         +--------------+  message or heartbeat   +--------------+ snapshot requested +------------+
   ----> |    SYNCED    | ----------------------> | GAP_DETECTED | -----------------> | RECOVERING |
         +--------------+  with seq > expected    +--------------+                    +------------+
                ^                                         ^                                 |
                |      snapshot + buffered messages       | snapshot too old, or a hole     |
                +----------- cover everything ------------+------- after it in the buffer --+
```

- **SYNCED**: `seq == last_seq + 1` is applied; `seq <= last_seq` is a duplicate and ignored; anything larger
  is a gap. The message is buffered, the state becomes GAP_DETECTED and the caller is told to ask for a snapshot.
- **GAP_DETECTED / RECOVERING**: every new message is buffered (a vector with capacity reserved up front).
  The caller sends the request (RECOVERING) and hands over the snapshot when it arrives.
- **Snapshot with sequence number S** = the book after every message up to S. The handler loads it, skips
  buffered messages with seq <= S, applies the rest while they are consecutive and is SYNCED if it reaches the
  end of the buffer without a hole. Otherwise (the snapshot is older than a lost message, or a packet was
  also lost during the recovery) it drops what it used and asks again. A snapshot older than the book we
  already have is not loaded at all.
- **Buffer overflow**: if the buffer fills up, it is emptied: the next snapshot will be newer than everything
  dropped, and if it is not, the hole check above asks again (test `BufferOverflowStillRecovers`).
- **Why the logic has no sockets**: `on_message`, `on_heartbeat`, `on_snapshot_requested` and `on_snapshot`
  are plain function calls, so each case (duplicates, late joiner, heartbeat after a lost tail, too old
  snapshot, hole during recovery, buffer overflow) is a unit test, and `RandomLoss` replays 40,000 updates
  under 0% to 50% packet loss with a lagging snapshot server and compares the book after every recovery.

`apps/handler.cpp` adds the I/O: a non-blocking UDP socket read up to 64 packets at a time (so a recovery
is never delayed long), a blocking TCP request for the snapshot, and checkpoints.

**Checkpoints.** After every recovery, every 1,000,000 updates and at the end, the handler writes
(seq, `OrderBook::hash()`). The hash mixes every level's price and size and the two state bits with the
splitmix64 finaliser, so any difference in any level changes it. `replay_bench --mode verify` rebuilds the
book from the file and compares the hash at the same seq. This checks the networked book against an
independent replay without sending the whole book anywhere.

## 5. Snapshot server and publisher

- **Where does the snapshot come from?** On an exchange, from the matching engine. Here the publisher sends
  every packet over a TCP connection to the snapshot server *before* sending it over UDP, so the server's book
  is never behind what any subscriber has seen; the server applies the feed with the same `OrderBook`.
  Over TCP nothing is lost or reordered, and the server counts sequence errors anyway (always 0).
- **One thread, one `poll()` loop** over the publisher connection, the two listening sockets and the clients:
  no locks and no data races by construction. Before answering a request it reads everything the publisher
  has sent, so the snapshot is as fresh as possible. Serving one took 97-121 µs at the median in the network
  runs.
- **Reading a TCP stream**: TCP delivers bytes, not packets, so the server keeps a buffer, decodes every
  complete packet and moves the incomplete rest to the front for the next read.
- **Publisher pacing** works per packet: updates collect in the packet while they are not due yet; once the
  publisher is more than 50 µs ahead of schedule it sends the packet and sleeps (a shorter sleep is not worth
  it, a sleep often overshoots by about that much).
- **`SIGPIPE`** (writing to a closed TCP connection kills the process by default) is ignored, so it becomes an
  ordinary error.

## 6. Sockets (`include/mdfeed/net.hpp`, `src/net.cpp`)

`net::Socket` owns one file descriptor and closes it in its destructor (RAII). It is move-only: copying would
make two objects close the same descriptor. Every failed system call throws `std::system_error` with the
`errno` text, so no error is silently ignored. Multicast settings are explained in the README.

## 7. How things were measured

- **Throughput**: `replay_bench --mode throughput`, compute time only (file reading measured separately),
  median of 5 passes, each with a fresh book. The `--top 3` variant copies the 3 best levels per side after each
  event into a pre-allocated buffer, the same output as the Numba replay.
- **Latency**: `std::chrono::steady_clock` around each update (`update-latency`) or each event
  (`event-latency`), into a histogram with 1-ns buckets (`stats.hpp`, no allocation while recording).
  Percentiles are nearest-rank: p99 is the smallest value with at least 99% of the values at or below it.
  The clock resolution (41 ns here) and the cost of two clock reads are measured and reported with the
  results, because they are larger than one update.
- **Numba baseline**: the unchanged lob-microstructure-research kernel on the same file, same chunk size,
  compilation excluded, median of 5 passes.
- **Network**: three processes on one machine; recovery time from gap detection to SYNCED; the book is checked
  at every checkpoint.

## 8. What a production system would do differently

- Kernel bypass (Solarflare ef_vi / OpenOnload, DPDK) or at least busy polling with `recvmmsg`, pinned cores,
  hardware timestamps on the network card.
- Two identical multicast feeds (A/B) from different networks, merged by sequence number: most single losses
  are filled from the other feed without any recovery.
- A retransmission service for small gaps; snapshots only for large ones or for late joiners.
- Many instruments: one book per instrument, often a sequence number per channel, books preallocated at start.
- The snapshot server serving clients from a copy of the book (or another thread) so that a slow client cannot
  delay the processing of the feed.
