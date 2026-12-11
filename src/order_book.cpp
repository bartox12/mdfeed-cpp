#include "mdfeed/order_book.hpp"

#include <algorithm>
#include <stdexcept>

namespace mdfeed {

namespace {

// splitmix64 finaliser: scrambles all 64 bits so that small input changes change the hash a lot.
constexpr std::uint64_t mix64(std::uint64_t x) noexcept {
  x ^= x >> 30U;
  x *= 0xBF58476D1CE4E5B9ULL;
  x ^= x >> 27U;
  x *= 0x94D049BB133111EBULL;
  x ^= x >> 31U;
  return x;
}

bool price_less(const Level& level, Price price) noexcept { return level.price < price; }

}  // namespace

// ------------------------------------------------------------------------------------- BookSide

BookSide::BookSide(Side side, std::size_t window_ticks, std::size_t far_capacity)
    : side_(side),
      window_(window_ticks),
      margin_(window_ticks / 8),
      qty_(window_ticks, 0),
      bits_(window_ticks / 64, 0) {
  if (window_ticks < 64 || !std::has_single_bit(window_ticks)) {
    throw std::invalid_argument("window_ticks must be a power of two >= 64");
  }
  far_.reserve(far_capacity);
}

void BookSide::set(Price price, Qty qty) noexcept {
  if (!placed_) {
    if (qty == 0) {
      return;  // removing a level from an empty side: nothing to do
    }
    place_window(price);
  }
  if (store(price, qty)) {
    maybe_recenter();
  }
}

bool BookSide::store(Price price, Qty qty) noexcept {
  const Price i = price - base_;
  if (i >= 0 && i < static_cast<Price>(window_)) {
    return store_in_window(static_cast<std::size_t>(i), qty);
  }
  store_far(price, qty);
  return true;  // a far level can be the best one (rare, so just re-check)
}

bool BookSide::store_in_window(std::size_t i, Qty qty) noexcept {
  Qty& slot = qty_[i];
  const bool was_set = slot != 0;
  slot = qty;
  const std::uint64_t bit = std::uint64_t{1} << (i % 64);
  const auto index = static_cast<std::int64_t>(i);

  if (qty != 0) {
    if (was_set) {
      return false;  // only the size changed
    }
    bits_[i / 64] |= bit;
    ++count_;
    if (better(index, best_)) {
      best_ = index;  // new best price
      return true;
    }
    return false;
  }

  if (!was_set) {
    return false;  // removing a level that was not there
  }
  bits_[i / 64] &= ~bit;
  --count_;
  if (index != best_) {
    return false;
  }
  // The best level is gone: the next one is the nearest set bit on the far side of it.
  best_ = is_bid() ? occupied_below(i) : occupied_above(i);
  return true;
}

void BookSide::store_far(Price price, Qty qty) noexcept {
  auto it = std::lower_bound(far_.begin(), far_.end(), price, price_less);
  const bool found = it != far_.end() && it->price == price;
  if (qty != 0) {
    if (found) {
      it->qty = qty;
    } else {
      far_.insert(it, Level{price, qty});  // allocates only beyond the reserved capacity
      ++count_;
    }
  } else if (found) {
    far_.erase(it);
    --count_;
  }
}

std::int64_t BookSide::occupied_below(std::size_t i) const noexcept {
  std::size_t w = i / 64;
  std::uint64_t bits = bits_[w] & ((std::uint64_t{1} << (i % 64)) - 1);  // bits below i only
  while (bits == 0) {
    if (w == 0) {
      return kNone;
    }
    bits = bits_[--w];
  }
  return static_cast<std::int64_t>(w * 64 + 63 - static_cast<std::size_t>(std::countl_zero(bits)));
}

std::int64_t BookSide::occupied_above(std::size_t i) const noexcept {
  std::size_t w = i / 64;
  const std::size_t b = i % 64;
  // bits above i only (shifting a 64-bit value by 64 is undefined, hence the b == 63 case)
  std::uint64_t bits = b == 63 ? 0 : bits_[w] & (~std::uint64_t{0} << (b + 1));
  while (bits == 0) {
    if (++w == bits_.size()) {
      return kNone;
    }
    bits = bits_[w];
  }
  return static_cast<std::int64_t>(w * 64 + static_cast<std::size_t>(std::countr_zero(bits)));
}

std::optional<Level> BookSide::best() const noexcept {
  if (count_ == 0) {
    return std::nullopt;
  }
  if (is_bid()) {
    if (!far_.empty() && far_.back().price >= window_end()) {
      return far_.back();  // a bid above the window beats everything in it
    }
    if (best_ != kNone) {
      return Level{base_ + best_, qty_[static_cast<std::size_t>(best_)]};
    }
    return far_.back();  // only far levels below the window are left
  }
  if (!far_.empty() && far_.front().price < base_) {
    return far_.front();
  }
  if (best_ != kNone) {
    return Level{base_ + best_, qty_[static_cast<std::size_t>(best_)]};
  }
  return far_.front();
}

Qty BookSide::qty_at(Price price) const noexcept {
  if (!placed_) {
    return 0;
  }
  const Price i = price - base_;
  if (i >= 0 && i < static_cast<Price>(window_)) {
    return qty_[static_cast<std::size_t>(i)];
  }
  const auto it = std::lower_bound(far_.begin(), far_.end(), price, price_less);
  return (it != far_.end() && it->price == price) ? it->qty : 0;
}

std::size_t BookSide::top(std::span<Level> out) const noexcept {
  std::size_t n = 0;
  if (out.empty()) {
    return 0;
  }
  for_each([&](const Level& level) {
    out[n++] = level;
    return n < out.size();
  });
  return n;
}

void BookSide::clear() noexcept {
  for (std::size_t w = 0; w < bits_.size(); ++w) {
    std::uint64_t bits = bits_[w];
    while (bits != 0) {  // only touch the non-empty levels
      qty_[w * 64 + static_cast<std::size_t>(std::countr_zero(bits))] = 0;
      bits &= bits - 1;
    }
    bits_[w] = 0;
  }
  far_.clear();
  best_ = kNone;
  count_ = 0;
  placed_ = false;  // the next price we see positions the window again
}

std::size_t BookSide::far_split() const noexcept {
  return static_cast<std::size_t>(std::lower_bound(far_.begin(), far_.end(), base_, price_less) -
                                  far_.begin());
}

void BookSide::place_window(Price center) noexcept {
  base_ = center - static_cast<Price>(window_ / 2);
  placed_ = true;
}

void BookSide::maybe_recenter() noexcept {
  const auto b = best();
  if (!b) {
    return;
  }
  const Price i = b->price - base_;
  if (i < static_cast<Price>(margin_) || i >= static_cast<Price>(window_ - margin_)) {
    recenter(b->price);
  }
}

void BookSide::recenter(Price center) noexcept {
  // Rare (never happens on the test day): copy all levels out, move the window, put them back.
  ++recenters_;
  scratch_.clear();
  for_each([this](const Level& level) {
    scratch_.push_back(level);
    return true;
  });
  clear();
  place_window(center);
  for (const Level& level : scratch_) {
    store(level.price, level.qty);
  }
}

// ------------------------------------------------------------------------------------ OrderBook

OrderBook::OrderBook(Config config)
    : bids_(Side::Bid, config.window_ticks, config.far_capacity),
      asks_(Side::Ask, config.window_ticks, config.far_capacity) {}

void OrderBook::apply(const BookUpdate& u) noexcept {
  if ((u.flags & kFlagSnapshot) != 0) {
    if (!in_snapshot_) {  // first row of a new exchange snapshot: start from an empty book
      clear();
      in_snapshot_ = true;
      started_ = true;
    }
  } else {
    in_snapshot_ = false;
    if (!started_) {  // no snapshot yet: we do not know the rest of the book
      ++skipped_;
      return;
    }
  }
  mutable_side(u.side).set(u.price, static_cast<Qty>(u.qty));
}

bool OrderBook::crossed() const noexcept {
  const auto bid = bids_.best();
  const auto ask = asks_.best();
  return bid && ask && bid->price >= ask->price;
}

void OrderBook::clear() noexcept {
  bids_.clear();
  asks_.clear();
}

std::uint32_t OrderBook::state_flags() const noexcept {
  return (started_ ? kStarted : 0U) | (in_snapshot_ ? kInSnapshot : 0U);
}

void OrderBook::save(BookSnapshot& out) const {
  out.book_flags = state_flags();
  out.bids.clear();  // keeps the capacity, so repeated saves stop allocating
  out.asks.clear();
  bids_.for_each([&out](const Level& level) {
    out.bids.push_back(level);
    return true;
  });
  asks_.for_each([&out](const Level& level) {
    out.asks.push_back(level);
    return true;
  });
}

void OrderBook::load(const BookSnapshot& in) noexcept {
  clear();
  for (const Level& level : in.bids) {
    bids_.set(level.price, level.qty);
  }
  for (const Level& level : in.asks) {
    asks_.set(level.price, level.qty);
  }
  started_ = (in.book_flags & kStarted) != 0;
  in_snapshot_ = (in.book_flags & kInSnapshot) != 0;
}

std::uint64_t OrderBook::hash() const noexcept {
  std::uint64_t h = mix64(0x51ED270B27F3A1C5ULL + state_flags());
  const auto add = [&h](const Level& level) {
    h = mix64(h ^ static_cast<std::uint64_t>(level.price));
    h = mix64(h ^ static_cast<std::uint64_t>(level.qty));
    return true;
  };
  bids_.for_each(add);
  h = mix64(h ^ bids_.level_count());  // separates the two sides
  asks_.for_each(add);
  return mix64(h ^ asks_.level_count());
}

bool operator==(const OrderBook& a, const OrderBook& b) noexcept {
  if (a.state_flags() != b.state_flags()) {
    return false;
  }
  for (const Side side : {Side::Bid, Side::Ask}) {
    const BookSide& x = a.side_of(side);
    const BookSide& y = b.side_of(side);
    if (x.level_count() != y.level_count()) {
      return false;
    }
    // Same number of levels and every level of x is in y with the same size => same sets.
    const bool same =
        x.for_each([&y](const Level& level) { return y.qty_at(level.price) == level.qty; });
    if (!same) {
      return false;
    }
  }
  return true;
}

}  // namespace mdfeed
