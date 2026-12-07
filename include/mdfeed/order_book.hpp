// L2 order book: for every price, the total size resting there (no individual orders).
//
// Each side is a "price ladder": an array indexed by price in ticks, so an update is one array
// write. The array covers a window of `window_ticks` prices; the rare prices outside it live in a
// small sorted vector. A bitmap with one bit per price says which levels are non-empty, so finding
// the next level when the best one empties is a couple of word operations. See docs/DESIGN.md.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "mdfeed/message.hpp"

namespace mdfeed {

struct Level {
  Price price = 0;
  Qty qty = 0;
  friend bool operator==(const Level&, const Level&) = default;
};

// One side of the book (all bids or all asks).
class BookSide {
 public:
  // window_ticks must be a power of two and at least 64.
  BookSide(Side side, std::size_t window_ticks, std::size_t far_capacity);

  // Sets the total size at `price`. qty == 0 removes the level. Never allocates unless the
  // sorted vector of far-away levels outgrows its reserved capacity.
  void set(Price price, Qty qty) noexcept;

  [[nodiscard]] Qty qty_at(Price price) const noexcept;
  [[nodiscard]] std::optional<Level> best() const noexcept;
  [[nodiscard]] std::size_t level_count() const noexcept { return count_; }
  [[nodiscard]] bool empty() const noexcept { return count_ == 0; }
  [[nodiscard]] Side side() const noexcept { return side_; }

  // Calls f(Level) for every level from the best price outwards until f returns false.
  // Returns false if f stopped the walk early.
  template <class F>
  bool for_each(F&& f) const;

  // Writes up to out.size() best levels into `out`; returns how many were written.
  std::size_t top(std::span<Level> out) const noexcept;

  void clear() noexcept;

  // Diagnostics, used by tests and the benchmark.
  [[nodiscard]] std::uint64_t recenters() const noexcept { return recenters_; }
  [[nodiscard]] std::size_t far_count() const noexcept { return far_.size(); }
  [[nodiscard]] Price window_low() const noexcept { return base_; }
  [[nodiscard]] std::size_t window_ticks() const noexcept { return window_; }

 private:
  static constexpr std::int64_t kNone = -1;

  [[nodiscard]] bool is_bid() const noexcept { return side_ == Side::Bid; }
  [[nodiscard]] Price window_end() const noexcept { return base_ + static_cast<Price>(window_); }
  // true if window index a is a better price than window index b (b may be kNone)
  [[nodiscard]] bool better(std::int64_t a, std::int64_t b) const noexcept {
    return b == kNone || (is_bid() ? a > b : a < b);
  }

  bool store(Price price, Qty qty) noexcept;  // returns true if the best price may have changed
  bool store_in_window(std::size_t i, Qty qty) noexcept;
  void store_far(Price price, Qty qty) noexcept;
  [[nodiscard]] std::int64_t occupied_below(std::size_t i) const noexcept;
  [[nodiscard]] std::int64_t occupied_above(std::size_t i) const noexcept;
  void place_window(Price center) noexcept;
  void maybe_recenter() noexcept;
  void recenter(Price center) noexcept;
  [[nodiscard]] std::size_t far_split() const noexcept;  // first far level above the window

  Side side_;
  std::size_t window_;          // number of prices covered by the arrays (power of two)
  std::size_t margin_;          // re-center when the best price gets this close to an edge
  Price base_ = 0;              // price of qty_[0]
  bool placed_ = false;         // window is positioned at the first price we see
  std::int64_t best_ = kNone;   // index of the best non-empty level inside the window
  std::size_t count_ = 0;       // non-empty levels, window + far
  std::uint64_t recenters_ = 0;
  std::vector<Qty> qty_;              // qty_[i] = size at price base_ + i (0 = empty)
  std::vector<std::uint64_t> bits_;   // bit i set <=> qty_[i] != 0
  std::vector<Level> far_;            // levels outside the window, sorted by price ascending
  std::vector<Level> scratch_;        // only used by recenter()
};

// The book state needed to continue exactly from a snapshot: levels, plus two flags.
struct BookSnapshot {
  Seq seq = 0;
  std::uint32_t book_flags = 0;
  std::vector<Level> bids;  // best (highest) first
  std::vector<Level> asks;  // best (lowest) first
};

class OrderBook {
 public:
  // Bits of state_flags().
  static constexpr std::uint32_t kStarted = 1U << 0;     // the first exchange snapshot has arrived
  static constexpr std::uint32_t kInSnapshot = 1U << 1;  // the last update was a snapshot row

  struct Config {
    std::size_t window_ticks = std::size_t{1} << 21;  // 2,097,152 ticks = 209,715 USDT
    std::size_t far_capacity = 4096;
  };

  OrderBook() : OrderBook(Config{}) {}
  explicit OrderBook(Config config);

  // Applies one feed message with the exchange's rules:
  //  * the first snapshot row after normal updates starts a new book (clear),
  //  * normal updates before the first snapshot cannot be placed and are skipped.
  void apply(const BookUpdate& u) noexcept;

  void set(Side side, Price price, Qty qty) noexcept { mutable_side(side).set(price, qty); }

  [[nodiscard]] const BookSide& bids() const noexcept { return bids_; }
  [[nodiscard]] const BookSide& asks() const noexcept { return asks_; }
  [[nodiscard]] const BookSide& side_of(Side s) const noexcept {
    return s == Side::Bid ? bids_ : asks_;
  }
  [[nodiscard]] std::optional<Level> best_bid() const noexcept { return bids_.best(); }
  [[nodiscard]] std::optional<Level> best_ask() const noexcept { return asks_.best(); }
  [[nodiscard]] bool crossed() const noexcept;

  void clear() noexcept;
  [[nodiscard]] std::uint32_t state_flags() const noexcept;
  [[nodiscard]] std::uint64_t skipped_updates() const noexcept { return skipped_; }

  void save(BookSnapshot& out) const;  // out.seq is left to the caller
  void load(const BookSnapshot& in) noexcept;

  // 64-bit fingerprint of every level on both sides and of state_flags().
  [[nodiscard]] std::uint64_t hash() const noexcept;

  // Same levels and flags (window positions do not matter).
  friend bool operator==(const OrderBook& a, const OrderBook& b) noexcept;

 private:
  BookSide& mutable_side(Side s) noexcept { return s == Side::Bid ? bids_ : asks_; }

  BookSide bids_;
  BookSide asks_;
  bool started_ = false;
  bool in_snapshot_ = false;
  std::uint64_t skipped_ = 0;
};

// ----------------------------------------------------------------------------------------------
// Template implementation (has to be in the header).
// ----------------------------------------------------------------------------------------------
template <class F>
bool BookSide::for_each(F&& f) const {
  const std::size_t split = far_split();  // far_[0, split) is below the window, the rest above
  if (is_bid()) {
    for (std::size_t k = far_.size(); k > split; --k) {  // far levels above the window
      if (!f(far_[k - 1])) return false;
    }
    if (best_ != kNone) {  // window, walking down from the best bid
      for (std::size_t w = static_cast<std::size_t>(best_) / 64 + 1; w-- > 0;) {
        std::uint64_t bits = bits_[w];
        while (bits != 0) {
          const auto b = static_cast<std::size_t>(63 - std::countl_zero(bits));
          const std::size_t i = w * 64 + b;
          if (!f(Level{base_ + static_cast<Price>(i), qty_[i]})) return false;
          bits &= ~(std::uint64_t{1} << b);
        }
      }
    }
    for (std::size_t k = split; k > 0; --k) {  // far levels below the window
      if (!f(far_[k - 1])) return false;
    }
  } else {
    for (std::size_t k = 0; k < split; ++k) {  // far levels below the window
      if (!f(far_[k])) return false;
    }
    if (best_ != kNone) {  // window, walking up from the best ask
      for (std::size_t w = static_cast<std::size_t>(best_) / 64; w < bits_.size(); ++w) {
        std::uint64_t bits = bits_[w];
        while (bits != 0) {
          const auto b = static_cast<std::size_t>(std::countr_zero(bits));
          const std::size_t i = w * 64 + b;
          if (!f(Level{base_ + static_cast<Price>(i), qty_[i]})) return false;
          bits &= bits - 1;  // clear the lowest set bit
        }
      }
    }
    for (std::size_t k = split; k < far_.size(); ++k) {  // far levels above the window
      if (!f(far_[k])) return false;
    }
  }
  return true;
}

}  // namespace mdfeed
