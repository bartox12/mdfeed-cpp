// Helpers shared by the tests: message builders, an obviously-correct reference book and a
// random but realistic stream of updates.
#pragma once

#include <algorithm>
#include <functional>
#include <iterator>
#include <map>
#include <random>
#include <vector>

#include "mdfeed/message.hpp"
#include "mdfeed/order_book.hpp"

namespace mdfeed::test {

inline BookUpdate make_update(Seq seq, Side side, Price price, std::uint32_t qty,
                              std::uint8_t flags = 0, std::int64_t ts_us = 0) {
  BookUpdate u;
  u.seq = seq;
  u.ts_us = ts_us;
  u.price = price;
  u.qty = qty;
  u.side = side;
  u.flags = flags;
  return u;
}

// Reference book: a sorted map per side. Slow, but easy to trust.
struct ReferenceBook {
  std::map<Price, Qty, std::greater<>> bids;  // highest first
  std::map<Price, Qty> asks;                  // lowest first
  bool started = false;
  bool in_snapshot = false;

  void set(Side side, Price price, Qty qty) {
    if (side == Side::Bid) {
      if (qty == 0) {
        bids.erase(price);
      } else {
        bids[price] = qty;
      }
    } else {
      if (qty == 0) {
        asks.erase(price);
      } else {
        asks[price] = qty;
      }
    }
  }

  // Same exchange rules as OrderBook::apply.
  void apply(const BookUpdate& u) {
    if ((u.flags & kFlagSnapshot) != 0) {
      if (!in_snapshot) {
        bids.clear();
        asks.clear();
        in_snapshot = true;
        started = true;
      }
    } else {
      in_snapshot = false;
      if (!started) {
        return;
      }
    }
    set(u.side, u.price, u.qty);
  }

  [[nodiscard]] std::vector<Level> levels(Side side) const {
    std::vector<Level> out;
    if (side == Side::Bid) {
      for (const auto& [p, q] : bids) out.push_back({p, q});
    } else {
      for (const auto& [p, q] : asks) out.push_back({p, q});
    }
    return out;
  }
};

inline std::vector<Level> levels_of(const BookSide& side) {
  std::vector<Level> out;
  side.for_each([&out](const Level& level) {
    out.push_back(level);
    return true;
  });
  return out;
}

struct StreamConfig {
  std::size_t updates = 20'000;
  std::size_t snapshot_levels = 50;  // rows of the opening exchange snapshot, per side
  Price mid = 1'000'000;             // ticks
  double far_probability = 0.02;     // a level thousands of ticks away
  double huge_probability = 0.002;   // a level millions of ticks away (outside any window)
  double sweep_probability = 0.02;   // remove the best level: moves the price
  std::uint64_t seed = 1;
};

// An exchange snapshot followed by random updates that never cross the book. Removals usually
// hit existing levels, and sweeps of the best level make the price drift.
inline std::vector<BookUpdate> random_stream(const StreamConfig& cfg) {
  std::mt19937_64 rng(cfg.seed);
  std::uniform_real_distribution<double> uni(0.0, 1.0);
  std::uniform_int_distribution<std::uint32_t> qty_dist(1, 5000);
  ReferenceBook book;
  std::vector<BookUpdate> out;
  Seq seq = 0;
  std::int64_t ts = 1'000'000;

  const auto emit = [&](Side side, Price price, std::uint32_t qty, std::uint8_t flags) {
    if (uni(rng) < 0.2) {
      ++ts;  // a new exchange event roughly every five updates
    }
    out.push_back(make_update(++seq, side, price, qty, flags, ts));
    book.apply(out.back());
  };

  for (std::size_t i = 0; i < cfg.snapshot_levels; ++i) {
    emit(Side::Bid, cfg.mid - 1 - static_cast<Price>(i), qty_dist(rng), kFlagSnapshot);
    emit(Side::Ask, cfg.mid + 1 + static_cast<Price>(i), qty_dist(rng), kFlagSnapshot);
  }
  while (out.size() < cfg.updates) {
    const Side side = uni(rng) < 0.5 ? Side::Bid : Side::Ask;
    const bool bid = side == Side::Bid;
    const Price best_bid = book.bids.empty() ? cfg.mid - 1 : book.bids.begin()->first;
    const Price best_ask = book.asks.empty() ? cfg.mid + 1 : book.asks.begin()->first;
    const double r = uni(rng);

    if (r < cfg.sweep_probability) {  // take out the best level
      if (bid && !book.bids.empty()) emit(side, best_bid, 0, 0);
      if (!bid && !book.asks.empty()) emit(side, best_ask, 0, 0);
      continue;
    }
    Price distance = std::uniform_int_distribution<Price>(1, 30)(rng);
    if (r < cfg.sweep_probability + cfg.huge_probability) {
      distance = std::uniform_int_distribution<Price>(1'000'000, 3'000'000)(rng);
    } else if (r < cfg.sweep_probability + cfg.huge_probability + cfg.far_probability) {
      distance = std::uniform_int_distribution<Price>(100, 20'000)(rng);
    }
    // Measured from the other side's best price, so a new level can never cross the book.
    Price price = bid ? best_ask - distance : best_bid + distance;
    std::uint32_t qty = qty_dist(rng);
    if (uni(rng) < 0.4) {  // a removal, usually of one of the 40 best levels
      qty = 0;
      const std::size_t size = bid ? book.bids.size() : book.asks.size();
      if (size > 0 && uni(rng) < 0.8) {
        const auto k = static_cast<std::ptrdiff_t>(std::uniform_int_distribution<std::size_t>(
            0, std::min<std::size_t>(size - 1, 40))(rng));
        price =
            bid ? std::next(book.bids.begin(), k)->first : std::next(book.asks.begin(), k)->first;
      }
    }
    if (price <= 0) {
      continue;
    }
    emit(side, price, qty, 0);
  }
  return out;
}

}  // namespace mdfeed::test
