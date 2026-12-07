// Replays a whole day from the binary file in one process (no network) and measures it.
//
//   replay_bench --input data/BTCUSDT_2026-11-01.bin --mode throughput --repeat 5
//
// Modes:
//   throughput      apply every update; at the end of every exchange event read the best bid
//                   and ask (or, with --top N, copy the N best levels per side, like the Python
//                   replay does). Timed per chunk, file reading excluded and reported separately.
//   update-latency  time every single update with the clock (resolution matters, see below)
//   event-latency   time every exchange event (all updates with one timestamp + top of book)
//   dump            validation output for tools/validate.py (--dump-top, --check-ts/--check-out)
//   verify          re-check the handler's checkpoints (--checkpoints FILE)
#include <algorithm>
#include <cstdio>
#include <iostream>
#include <string>
#include <vector>

#include "checkpoint.hpp"
#include "cli.hpp"
#include "mdfeed/alloc_counter.hpp"
#include "mdfeed/day_file.hpp"
#include "mdfeed/order_book.hpp"
#include "mdfeed/stats.hpp"

namespace mdfeed {
namespace {

using cli::Args;
using cli::Json;

std::string build_info() {
#if defined(__clang__)
  std::string compiler = "clang " __clang_version__;
#elif defined(__GNUC__)
  std::string compiler = "gcc " __VERSION__;
#else
  std::string compiler = "unknown";
#endif
#if defined(NDEBUG)
  compiler += ", NDEBUG";
#endif
#if defined(__SANITIZE_ADDRESS__)
  compiler += ", ASan";
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
  compiler += ", ASan";
#endif
#endif
  return compiler;
}

// Appends ts, seq and `depth` levels per side as int64 values (missing level: price 0, qty 0).
void append_top(std::vector<std::int64_t>& out, const OrderBook& book, const BookUpdate& u,
                std::span<Level> scratch_bid, std::span<Level> scratch_ask) {
  const std::size_t nb = book.bids().top(scratch_bid);
  const std::size_t na = book.asks().top(scratch_ask);
  out.push_back(u.ts_us);
  out.push_back(static_cast<std::int64_t>(u.seq));
  for (std::size_t k = 0; k < scratch_bid.size(); ++k) {
    out.push_back(k < nb ? scratch_bid[k].price : 0);
    out.push_back(k < nb ? scratch_bid[k].qty : 0);
    out.push_back(k < na ? scratch_ask[k].price : 0);
    out.push_back(k < na ? scratch_ask[k].qty : 0);
  }
}

struct Common {
  std::uint64_t messages = 0;
  std::uint64_t events = 0;
  std::uint64_t crossed_events = 0;
};

Json book_info(const OrderBook& book) {
  return Json()
      .add("bid_levels", book.bids().level_count())
      .add("ask_levels", book.asks().level_count())
      .add("far_levels", book.bids().far_count() + book.asks().far_count())
      .add("window_recenters", book.bids().recenters() + book.asks().recenters())
      .add("skipped_before_first_snapshot", book.skipped_updates())
      .add("hash", std::to_string(book.hash()));
}

// ------------------------------------------------------------------------------- throughput
int throughput(const Args& args, DayFileReader& reader, std::vector<BookUpdate>& buf) {
  const auto repeat = args.u64("repeat", 1);
  const auto top_n = static_cast<std::size_t>(args.u64("top", 0));
  std::vector<Level> top_bid(std::max<std::size_t>(top_n, 1));
  std::vector<Level> top_ask(std::max<std::size_t>(top_n, 1));
  // Output rows for --top: one row per event, at most one per message in a chunk.
  std::vector<std::int64_t> rows;
  rows.reserve(top_n == 0 ? 0 : buf.size() * (2 + 4 * top_n));

  std::vector<double> compute_s;
  std::vector<double> io_s;
  std::uint64_t allocations = 0;
  Common c;
  Json final_book;
  for (std::uint64_t pass = 0; pass < repeat; ++pass) {
    OrderBook book;  // fresh book: all its memory is allocated here, outside the timing
    reader.rewind();
    c = {};
    std::uint64_t compute_ns = 0;
    std::uint64_t io_ns = 0;
    while (true) {
      const std::uint64_t t_io = now_ns();
      const std::size_t n = reader.read(buf);
      io_ns += now_ns() - t_io;
      if (n == 0) break;

      rows.clear();  // keeps its capacity: no allocation
      const std::uint64_t allocs_before = allocation_count();
      const std::uint64_t t0 = now_ns();
      for (std::size_t i = 0; i < n; ++i) {
        const BookUpdate& u = buf[i];
        book.apply(u);
        if ((u.flags & kFlagEndOfEvent) != 0) {  // the book is consistent: read it
          ++c.events;
          c.crossed_events += book.crossed() ? 1 : 0;
          if (top_n != 0) {
            append_top(rows, book, u, top_bid, top_ask);
          }
        }
      }
      compute_ns += now_ns() - t0;
      allocations += allocation_count() - allocs_before;
      c.messages += n;
    }
    compute_s.push_back(static_cast<double>(compute_ns) / 1e9);
    io_s.push_back(static_cast<double>(io_ns) / 1e9);
    final_book = book_info(book);
    std::cerr << "pass " << pass + 1 << "/" << repeat << ": compute " << compute_s.back()
              << " s, file read " << io_s.back() << " s\n";
  }
  std::string passes = "[";
  for (std::size_t i = 0; i < compute_s.size(); ++i) {
    passes += (i ? ", " : "") + std::to_string(compute_s[i]);
  }
  passes += "]";
  const auto median = [](std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
  };
  const double compute = median(compute_s);
  const double io = median(io_s);

  cli::emit(args, Json()
                      .add("mode", "throughput")
                      .add("build", build_info())
                      .add("messages", c.messages)
                      .add("events", c.events)
                      .add("crossed_events", c.crossed_events)
                      .add("top_levels_copied_per_event", top_n)
                      .add("passes", repeat)
                      .add("compute_seconds_per_pass", passes)
                      .add("compute_seconds_median", compute)
                      .add("compute_seconds_min", *std::min_element(compute_s.begin(), compute_s.end()))
                      .add("messages_per_second_median", static_cast<double>(c.messages) / compute)
                      .add("ns_per_message_median", compute * 1e9 / static_cast<double>(c.messages))
                      .add("file_read_seconds_median", io)
                      .add("end_to_end_seconds_median", compute + io)
                      .add("heap_allocations_in_replay_loop", allocations)
                      .add("final_book", final_book));
  return 0;
}

// --------------------------------------------------------------------------- update latency
int update_latency(const Args& args, DayFileReader& reader, std::vector<BookUpdate>& buf) {
  const ClockInfo clock = measure_clock();
  LatencyHistogram empty_timer(100'000);  // two clock reads with nothing in between
  for (int i = 0; i < 1'000'000; ++i) {
    const std::uint64_t t0 = now_ns();
    const std::uint64_t t1 = now_ns();
    empty_timer.record(t1 - t0);
  }
  LatencyHistogram hist(100'000);  // 1 ns buckets up to 100 us
  OrderBook book;
  std::uint64_t messages = 0;
  while (const std::size_t n = reader.read(buf)) {
    for (std::size_t i = 0; i < n; ++i) {
      const std::uint64_t t0 = now_ns();
      book.apply(buf[i]);
      const std::uint64_t t1 = now_ns();
      hist.record(t1 - t0);
    }
    messages += n;
  }
  cli::emit(args, Json()
                      .add("mode", "update-latency")
                      .add("build", build_info())
                      .add("messages", messages)
                      .add("clock_resolution_ns", clock.resolution_ns)
                      .add("clock_call_ns", clock.call_overhead_ns)
                      .add("empty_timer_ns", empty_timer.summary())
                      .add("update_ns", hist.summary())
                      .add("over_100us", hist.overflow_count()));
  return 0;
}

// ---------------------------------------------------------------------------- event latency
int event_latency(const Args& args, DayFileReader& reader, std::vector<BookUpdate>& buf) {
  const ClockInfo clock = measure_clock();
  LatencyHistogram hist(1'000'000);  // 1 ns buckets up to 1 ms
  LatencyHistogram per_update(100'000);  // event time / updates in the event
  OrderBook book;
  std::uint64_t messages = 0;
  std::uint64_t in_event = 0;
  std::uint64_t crossed = 0;
  std::uint64_t t_start = now_ns();
  while (const std::size_t n = reader.read(buf)) {
    t_start = now_ns();  // do not count the file read in the first event of the chunk
    for (std::size_t i = 0; i < n; ++i) {
      const BookUpdate& u = buf[i];
      book.apply(u);
      ++in_event;
      if ((u.flags & kFlagEndOfEvent) != 0) {
        crossed += book.crossed() ? 1 : 0;  // read the top of the book, as a strategy would
        const std::uint64_t t_end = now_ns();
        hist.record(t_end - t_start);
        per_update.record((t_end - t_start) / in_event);
        in_event = 0;
        t_start = t_end;
      }
    }
    messages += n;
  }
  cli::emit(args, Json()
                      .add("mode", "event-latency")
                      .add("build", build_info())
                      .add("messages", messages)
                      .add("events", hist.count())
                      .add("crossed_events", crossed)
                      .add("clock_resolution_ns", clock.resolution_ns)
                      .add("clock_call_ns", clock.call_overhead_ns)
                      .add("event_ns", hist.summary())
                      .add("event_ns_per_update", per_update.summary()));
  return 0;
}

// ------------------------------------------------------------------------------------- dump
// --dump-top FILE (--top N): one row per event: ts, seq, N x (bid px, bid qty, ask px, ask qty)
// --check-ts FILE --check-out FILE (--check-depth D): the same with D levels, only at the
//   (sorted) timestamps listed in FILE, for comparison with Tardis' top-25 snapshots.
int dump(const Args& args, DayFileReader& reader, std::vector<BookUpdate>& buf) {
  const auto top_n = static_cast<std::size_t>(args.u64("top", 3));
  const auto depth = static_cast<std::size_t>(args.u64("check-depth", 25));
  std::vector<std::int64_t> check_ts;
  if (args.has("check-ts")) {
    const FilePtr f = open_file(args.required("check-ts"), "rb");
    std::int64_t t = 0;
    while (std::fread(&t, sizeof(t), 1, f.get()) == 1) check_ts.push_back(t);
  }
  FilePtr top_out = args.has("dump-top") ? open_file(args.str("dump-top"), "wb") : nullptr;
  FilePtr check_out = args.has("check-out") ? open_file(args.str("check-out"), "wb") : nullptr;

  std::vector<Level> tb(top_n), ta(top_n), cb(depth), ca(depth);
  std::vector<std::int64_t> row;
  std::size_t ci = 0;
  std::uint64_t events = 0, checks_found = 0, checks_missing = 0, crossed = 0;
  OrderBook book;
  while (const std::size_t n = reader.read(buf)) {
    for (std::size_t i = 0; i < n; ++i) {
      const BookUpdate& u = buf[i];
      book.apply(u);
      if ((u.flags & kFlagEndOfEvent) == 0) continue;
      ++events;
      crossed += book.crossed() ? 1 : 0;
      if (top_out) {
        row.clear();
        append_top(row, book, u, tb, ta);
        std::fwrite(row.data(), sizeof(std::int64_t), row.size(), top_out.get());
      }
      while (ci < check_ts.size() && check_ts[ci] < u.ts_us) {
        ++ci;  // a requested time with no event of its own
        ++checks_missing;
      }
      if (ci < check_ts.size() && check_ts[ci] == u.ts_us) {
        row.clear();
        append_top(row, book, u, cb, ca);
        if (check_out) std::fwrite(row.data(), sizeof(std::int64_t), row.size(), check_out.get());
        ++ci;
        ++checks_found;
      }
    }
  }
  cli::emit(args, Json()
                      .add("mode", "dump")
                      .add("events", events)
                      .add("crossed_events", crossed)
                      .add("top_levels", top_n)
                      .add("check_depth", depth)
                      .add("check_timestamps", check_ts.size())
                      .add("checks_found", checks_found)
                      .add("checks_missing", checks_missing + (check_ts.size() - ci)));
  return 0;
}

// ----------------------------------------------------------------------------------- verify
int verify(const Args& args, DayFileReader& reader, std::vector<BookUpdate>& buf) {
  const auto checkpoints = read_checkpoints(args.required("checkpoints"));
  std::size_t k = 0;
  std::uint64_t matched = 0, mismatched = 0, by_kind[4] = {0, 0, 0, 0}, ok_by_kind[4] = {0, 0, 0, 0};
  OrderBook book;
  while (k < checkpoints.size()) {
    const std::size_t n = reader.read(buf);
    if (n == 0) break;
    for (std::size_t i = 0; i < n && k < checkpoints.size(); ++i) {
      book.apply(buf[i]);
      while (k < checkpoints.size() && checkpoints[k].seq == buf[i].seq) {
        const bool ok = book.hash() == checkpoints[k].hash;
        const auto kind = std::min<std::uint32_t>(checkpoints[k].kind, 3);
        ++by_kind[kind];
        ok_by_kind[kind] += ok ? 1 : 0;
        (ok ? matched : mismatched) += 1;
        if (!ok && mismatched <= 5) {
          std::cerr << "MISMATCH at seq " << checkpoints[k].seq << " (kind " << kind << ")\n";
        }
        ++k;
      }
    }
  }
  const std::uint64_t not_reached = checkpoints.size() - k;
  cli::emit(args, Json()
                      .add("mode", "verify")
                      .add("checkpoints", checkpoints.size())
                      .add("matched", matched)
                      .add("mismatched", mismatched)
                      .add("not_reached", not_reached)
                      .add("after_recovery", Json().add("total", by_kind[kAfterRecovery]).add("matched", ok_by_kind[kAfterRecovery]))
                      .add("periodic", Json().add("total", by_kind[kPeriodic]).add("matched", ok_by_kind[kPeriodic]))
                      .add("final", Json().add("total", by_kind[kFinal]).add("matched", ok_by_kind[kFinal])));
  return mismatched == 0 && not_reached == 0 ? 0 : 1;
}

}  // namespace
}  // namespace mdfeed

int main(int argc, char** argv) {
  using namespace mdfeed;
  try {
    const cli::Args args(argc, argv);
    DayFileReader reader(args.required("input"));
    std::vector<BookUpdate> buf(static_cast<std::size_t>(args.u64("chunk", 1U << 22)));
    const std::string mode = args.str("mode", "throughput");
    if (mode == "throughput") return throughput(args, reader, buf);
    if (mode == "update-latency") return update_latency(args, reader, buf);
    if (mode == "event-latency") return event_latency(args, reader, buf);
    if (mode == "dump") return dump(args, reader, buf);
    if (mode == "verify") return verify(args, reader, buf);
    std::cerr << "unknown --mode " << mode << "\n";
    return 2;
  } catch (const std::exception& e) {
    std::cerr << "replay_bench: " << e.what() << "\n";
    return 1;
  }
}
