# mdfeed-cpp

**A market data feed handler in C++20: a UDP multicast feed with sequence numbers, gap detection and
recovery from TCP snapshots, and an L2 order book that replays a full day of BTCUSDT (79 million updates)
in 0.32 s.**

This is how exchanges distribute market data: a fast but lossy UDP multicast stream for every book change,
and a reliable TCP service that sends the whole book when a subscriber has lost packets. The project
builds all three parts (the exchange's publisher, its snapshot server and a subscriber's feed handler) and
runs them on one real day of Binance BTCUSDT perpetual futures order book data, the same data as in
[lob-microstructure-research](https://github.com/bartox12/lob-microstructure-research). No number in this
README is written before the code producing it has been run; every one of them is in `results/`.

| | |
|---|---|
| Replay of the whole day (79,438,130 updates) | **0.320 s, 4.0 ns per update**, no heap allocation |
| Same work as the Python/Numba version | **1.54x faster** |
| Book vs the Python project and vs Tardis | **100% exact** on 3,242,441 events, 2,071,374 snapshots, 1,439,837 quotes |
| 1% of UDP packets dropped | 18,422 gaps, all recovered (median 272 µs); the book matches at every one of 18,502 checkpoints |

## Architecture

```
                     data/BTCUSDT_2026-11-01.bin: 79,438,130 updates, 32 bytes each
                                            |
                                            v
                                   +-----------------+
                                   |    publisher    |  plays the exchange; can drop packets on purpose
                                   +-----------------+
             every packet, TCP (lossless) |       | UDP multicast 239.255.0.1:30001 (lossy)
                                          v       v   packets of up to 45 updates + heartbeats
  +------------------------------------------+   +--------------------------------------------+
  | snapshot_server                          |   | handler                                    |
  |  applies the full feed to its own book;  |   |  checks sequence numbers, keeps the book:  |
  |  on request sends every level + the seq  |<--|  SYNCED -> GAP_DETECTED -> RECOVERING      |
  |  number the book is valid for            |-->|         -> SYNCED                          |
  +------------------------------------------+   +--------------------------------------------+
                                      TCP :30003   request / snapshot (~39,000 levels, ~630 KB)
```

| Program | What it does |
|---------|--------------|
| `publisher` | Reads the day file and sends it as UDP multicast packets of up to 45 updates (one packet fits a 1,500-byte Ethernet frame). Sends heartbeats when idle and an end-of-session heartbeat. `--drop-rate` drops packets, `--rate` / `--speed` set the pace. Every packet also goes over TCP to the snapshot server. |
| `snapshot_server` | The exchange's recovery service: keeps its own book from the lossless TCP copy of the feed and answers snapshot requests with all levels and the sequence number they include. One thread, one `poll()` loop. |
| `handler` | The subscriber. Applies in-order updates; on a gap it buffers new updates, fetches a snapshot over TCP, replays the buffer from the right sequence number and is in sync again. Writes checkpoints (sequence number, book hash). |
| `replay_bench` | The same order book without any network: throughput and latency benchmarks, a dump of the book for validation, and the check of the handler's checkpoints. |

The logic lives in a small library (`include/mdfeed/`, `src/`): the binary message formats, the order book,
the feed handler state machine (no sockets inside, so it is unit tested with simulated losses) and RAII
wrappers around POSIX sockets.

## Quick start

Requirements: CMake 3.20 or newer, a C++20 compiler (Apple clang from the Xcode Command Line Tools on a Mac;
tested here with gcc 11 and 13 and clang 18 on Linux), [uv](https://docs.astral.sh/uv/) for the Python tools. The data comes from
lob-microstructure-research (`make data` there), checked out next to this repository.

```bash
scripts/run.sh test           # release build (warnings are errors) and 49 unit tests
scripts/run.sh asan           # the same tests with AddressSanitizer + UndefinedBehaviorSanitizer
scripts/run.sh data           # ../lob-microstructure-research Parquet -> data/BTCUSDT_2026-11-01.bin (2.5 GB)
scripts/run.sh bench          # replay benchmark -> results/replay_*.json
scripts/run.sh bench-python   # the Numba baseline on the same file -> results/numba_baseline.json
scripts/run.sh validate       # C++ book vs the Python project and Tardis -> results/validation_2026-11-01.json
scripts/run.sh network        # publisher + snapshot server + handler at 0%, 0.1%, 1% loss -> results/network_*
scripts/run.sh all            # everything above, plus `stats` and the Python tests
```

The three programs by hand, in three terminals:

```bash
build/release/snapshot_server
build/release/handler --checkpoints /tmp/cp.bin
build/release/publisher --input data/BTCUSDT_2026-11-01.bin --drop-rate 0.01 --rate 1000000
# then: is the handler's book right at every checkpoint?
build/release/replay_bench --input data/BTCUSDT_2026-11-01.bin --mode verify --checkpoints /tmp/cp.bin
```

Without the market data, `cd tools && uv run python synthetic.py --out ../data/synthetic.bin` writes a random
day in the same format. Every program prints a JSON summary; `--json FILE` saves it.

## Results

**Machine.** All numbers come from one machine: a Linux virtual machine (Ubuntu 22.04, 4 vCPUs, 3.8 GB,
gcc 11.4 with `-O3`) on an Apple Silicon MacBook Air (`results/machine.txt`). The C++ and the Python numbers
were measured there one after the other, on the same file. Native macOS numbers are not measured yet.

### Replay benchmark (no network)

`replay_bench` reads the day file in chunks of 4 M updates and applies every update to the book. After the
last update of each exchange timestamp (an *event*: Binance publishes the book in batches, 3,242,441 of
them on this day) it reads the book, as a trading strategy would. Only the replay is timed; reading the file
is reported separately.

| Replay of the whole day (79,438,130 updates) | Seconds | ns per update | Updates per second |
|---|---:|---:|---:|
| C++, read best bid/ask after each event | 0.320 | 4.03 | 248 M |
| C++, copy top 3 levels per side after each event | 0.363 | 4.57 | 219 M |
| Python/Numba (lob-microstructure-research kernel), same work | 0.559 | 7.04 | 142 M |

Same work, C++ vs Numba: 1.54x. Median of 5 passes; reading the file (not timed above) takes 0.92 s. Heap allocations in the C++ replay loop: 0.

**Latency.** The clock on Apple Silicon ticks every 41.7 ns, ten times longer than an average update, so a
single update can only be timed as "0 ticks" or "1 tick". The table shows both single updates and whole
events (all updates of one exchange timestamp plus reading the top of the book):

| Timed unit | Count | p50 | p90 | p99 | p99.9 | max |
|---|---:|---:|---:|---:|---:|---:|
| one update (clock ticks are 41.7 ns) | 79,438,130 | 0 ns | 42 ns | 42 ns | 84 ns | 34.6 µs |
| one exchange event: its updates + top of book | 3,242,441 | 83 ns | 167 ns | 583 ns | 3.2 µs | 499.7 µs |
| one event divided by its number of updates | 3,242,441 | 4 ns | 6 ns | 10 ns | 19 ns | 31.2 µs |

Clock: resolution 41 ns, one read 15.9 ns. Two clock reads with nothing in between: p50 0 ns, p99.9 42 ns.

So 99% of updates finish within one clock tick and 99.9% within two. The rare long ones (tens to hundreds of
microseconds) are the virtual machine's scheduler interrupting the process, not the book: no update allocates
memory or takes a lock. p99 means "99% of the measured values are at or below this".

**Python/Numba comparison.** `tools/bench_python.py` runs the unchanged replay kernel of
lob-microstructure-research (copied to `tools/lob_ladder.py`) on the same file, with the same chunk size,
doing the same work as the second C++ row: apply every update and copy the top 3 levels per side after each
event. Compilation and building its input arrays are not timed, like the file reading in C++. The Numba
version is already a fast design (a flat price array per side, O(1) updates), so the gap is 1.54x, not 100x.
Likely reasons, not measured one by one: integer sizes instead of `float64`, a bitmap that finds the next
non-empty level 64 prices at a time instead of one at a time, and no small arrays allocated per event.
(lob-microstructure-research reports 2-4 s per day: that includes reading Parquet, this does not.)

### Packet loss and recovery

`scripts/run.sh network`: publisher, snapshot server and handler on one machine, UDP multicast over the
loopback interface. The publisher sends 1 M updates per second (the real day averages about 920 per second,
so this is about 1,000 times faster than real time) and drops packets at random on purpose. The handler
writes a checkpoint (sequence number and a 64-bit hash of the whole book) after every recovery, every
1,000,000 updates and at the end; `replay_bench --mode verify` then rebuilds the book from the file without
any network and compares the hash at the same sequence numbers.

| Packets dropped by the publisher | Pace (updates/s) | Updates lost in total | Gaps detected | Recoveries | Recovery time p50 / p99 / max | Checkpoints matching the replay |
|---|---:|---:|---:|---:|---:|---:|
| 0% | 1.0 M | 0 (0 on purpose) | 0 | 0 | - | 80 of 80 |
| 0.1% | 1.0 M | 80,475 (80,475 on purpose) | 1,886 | 1,886 | 316 / 464 / 2,947 µs | 1,966 of 1,966 |
| 1% | 1.0 M | 804,126 (804,126 on purpose) | 18,422 | 18,422 | 272 / 347 / 2,080 µs | 18,502 of 18,502 |
| 0% at full speed | 7.4 M | 1,209,825 (0 on purpose) | 211 | 211 | 313 / 761 / 2,059 µs | 291 of 291 |

- **Every loss is detected and repaired.** After each of the 20,519 recoveries the book is identical to the
  one rebuilt from the file. Recovery time runs from noticing the gap to being in sync again: one TCP round
  trip with a snapshot of about 39,000 levels (630 KB), loading it, and replaying the buffered updates.
- **There are fewer gaps than dropped packets** (1,886 gaps for 1,893 dropped packets at 0.1%) because a
  packet lost while a recovery is already under way does not start a new gap: the next snapshot covers it.
- **At full speed the kernel drops packets by itself.** With no packet dropped on purpose, 1.5% of the
  updates never arrive: the handler's UDP receive buffer (416 KB, the limit of this machine's
  `net.core.rmem_max`, of the 8 MB asked for) overflows whenever the handler is not scheduled for a moment.
  This is the usual way UDP market data gets lost in practice, and the same recovery handles it.

### Validation

`tools/validate.py` replays the day in C++ (`replay_bench --mode dump`) and compares the book, as whole
ticks and lots, with three independent sources: the book rebuilt by lob-microstructure-research, and Tardis's
own top-25 snapshots and best quotes, computed by Tardis from the same exchange feed.

| C++ book compared with | Compared | Exact match |
|---|---:|---:|
| lob-microstructure-research (Python/Numba): top 3 levels per side after every event | 3,242,441 | 100% |
| Tardis `book_snapshot_25`: all 25 levels per side, every 100th snapshot | 20,714 | 100% |
| Tardis `book_snapshot_25`: top 3 levels per side, every snapshot | 2,071,374 | 100% |
| Tardis `quotes`: best bid and ask, price and size | 1,439,837 | 100% |
| crossed book (best bid >= best ask) after an event | 3,242,441 | 0 occurrences |

The handler's book over the network was also identical at the end of every run (the same final hash as the
replay). The unit tests compare the book with a deliberately simple `std::map` book (top 10 levels after
every one of 90,000 random updates, all levels every 1,000), for four window sizes, and run the recovery logic
under 0% to 50% simulated packet loss.

## Design decisions

Details and the alternatives that were rejected: [docs/DESIGN.md](docs/DESIGN.md).

- **Order book: an array indexed by price, plus a bitmap.** Prices are integers (ticks of 0.1 USDT, sizes in
  lots of 0.001 BTC), so each side is an array with one slot per price: an update is one array write. The
  data decided the size. Most updates land far from the best price (only 4.8% within 10 ticks of it, 17%
  between 10,000 and 100,000 USDT away) and a side holds up to 23,722 levels, so the array covers 2^21 ticks
  (about 210,000 USDT) around the first price: only 273 of the 79 million updates (0.0003%) fall outside and go to a small sorted
  vector. One bit per price says which levels are non-empty, so the next best level is found 64 prices at a
  time with one CPU instruction (`countl_zero`).
- **No memory allocation in the hot path.** All arrays are allocated when the book is created. A test with a
  counting `operator new` checks that 50,000 updates allocate nothing; the benchmark reports the same for the
  whole day.
- **Fixed-size binary messages.** A 32-byte update record (two per 64-byte cache line), a 16-byte packet
  header, little-endian, copied with `memcpy`; every received packet is checked before use.
- **The protocol logic has no sockets in it.** `FeedHandler` gets messages, heartbeats and snapshots and says
  when to ask for a snapshot, so every recovery case is a plain unit test; the programs only do I/O.
- **Every program is single-threaded**: a `poll()` loop, no locks.

## Multicast on Linux and macOS

Multicast on one machine needs four socket settings (`src/net.cpp`): the sender picks the loopback interface
(`IP_MULTICAST_IF` = 127.0.0.1; otherwise macOS sends via the default route, e.g. Wi-Fi, and fails with "No
route to host" when Wi-Fi is off), keeps local delivery on (`IP_MULTICAST_LOOP`), and limits the TTL to 1 so
nothing leaves the machine; the receiver joins the group on 127.0.0.1 (`IP_ADD_MEMBERSHIP`). macOS reports a
full send queue as `ENOBUFS`, which the publisher waits out and counts. The results above were measured on
Linux. To check another machine quickly: `scripts/network.sh data/synthetic.bin 0.01`. If multicast does not
work somewhere, `--unicast` on both `publisher` and `handler` sends plain UDP to 127.0.0.1 with the same
sequence numbers and recovery.

## Limitations and next steps

- **Measured in a virtual machine, on one laptop.** The VM's scheduler causes the worst-case latencies and its
  small receive buffer the losses at full speed. Next: native macOS and a Linux server with pinned cores.
- **Loopback only.** No network card, no switch, no kernel bypass (e.g. DPDK, ef_vi), which is where most of
  a real feed handler's latency budget goes.
- **Recovery always fetches the whole book** (about 630 KB). Exchanges also offer retransmission of a range of
  sequence numbers, which is much cheaper for small gaps; the snapshot would then be the fallback.
- **One instrument, one day** (a Sunday). A real handler keeps thousands of books and a sequence number per
  channel.
- **Price levels only (L2).** Feeds with individual orders (L3, e.g. NASDAQ ITCH) need an order-level book; one
  is in lob-microstructure-research.
- **The clock resolution (41.7 ns)** hides the distribution of single updates below one tick.

## Repository layout

```
include/mdfeed/   message.hpp (binary formats), order_book.hpp, feed_handler.hpp (state machine),
                  net.hpp (RAII sockets), stats.hpp (latency histogram), day_file.hpp, alloc_counter.hpp
src/              their implementations
apps/             publisher.cpp, snapshot_server.cpp, handler.cpp, replay_bench.cpp (+ cli.hpp, checkpoint.hpp)
tests/            GoogleTest: messages, order book vs a std::map reference, gap detection and recovery
tools/            Python (uv): convert.py, validate.py, bench_python.py, book_stats.py, report.py, tests
scripts/          run.sh (every step), network.sh (one network run), machine_info.sh
results/          JSON from every run used in this README (`cd tools && uv run python report.py` prints the tables)
docs/             DESIGN.md, WALKTHROUGH_PL.md, INTERVIEW_QA.md
```
