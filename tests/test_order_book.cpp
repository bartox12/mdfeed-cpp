#include "mdfeed/order_book.hpp"

#include <gtest/gtest.h>

#include <array>

#include "mdfeed/alloc_counter.hpp"
#include "test_util.hpp"

namespace mdfeed {
namespace {

using test::levels_of;
using test::make_update;

OrderBook::Config small_window(std::size_t ticks) { return {ticks, 64}; }

TEST(OrderBook, EmptyBookHasNoBestPrices) {
  OrderBook book;
  EXPECT_FALSE(book.best_bid());
  EXPECT_FALSE(book.best_ask());
  EXPECT_EQ(book.bids().level_count(), 0U);
  EXPECT_FALSE(book.crossed());
}

TEST(OrderBook, AddChangeAndRemoveLevels) {
  OrderBook book;
  book.set(Side::Bid, 1000, 5);
  book.set(Side::Bid, 999, 7);
  book.set(Side::Ask, 1001, 3);
  ASSERT_TRUE(book.best_bid());
  EXPECT_EQ(*book.best_bid(), (Level{1000, 5}));
  EXPECT_EQ(*book.best_ask(), (Level{1001, 3}));

  book.set(Side::Bid, 1000, 9);  // size change of the best level
  EXPECT_EQ(*book.best_bid(), (Level{1000, 9}));
  EXPECT_EQ(book.bids().level_count(), 2U);

  book.set(Side::Bid, 1000, 0);  // best level removed -> next one
  EXPECT_EQ(*book.best_bid(), (Level{999, 7}));
  EXPECT_EQ(book.bids().level_count(), 1U);

  book.set(Side::Bid, 999, 0);
  EXPECT_FALSE(book.best_bid());
  EXPECT_TRUE(book.bids().empty());
}

TEST(OrderBook, RemovingAMissingLevelIsANoOp) {
  OrderBook book;
  book.set(Side::Ask, 500, 0);  // empty side
  EXPECT_TRUE(book.asks().empty());
  book.set(Side::Ask, 500, 1);
  book.set(Side::Ask, 501, 0);  // non-empty side, missing level
  EXPECT_EQ(book.asks().level_count(), 1U);
  EXPECT_EQ(*book.best_ask(), (Level{500, 1}));
}

TEST(OrderBook, BestMovesAcrossManyEmptyWords) {
  // Next level 1000 ticks away: the bitmap scan has to skip ~15 empty 64-bit words.
  OrderBook book;
  book.set(Side::Ask, 10'000, 1);
  book.set(Side::Ask, 11'000, 2);
  book.set(Side::Ask, 10'000, 0);
  EXPECT_EQ(*book.best_ask(), (Level{11'000, 2}));
  book.set(Side::Bid, 9'000, 1);
  book.set(Side::Bid, 8'000, 2);
  book.set(Side::Bid, 9'000, 0);
  EXPECT_EQ(*book.best_bid(), (Level{8'000, 2}));
}

TEST(OrderBook, LevelsAtBitmapWordBoundaries) {
  // The first price lands on window index 2^20, a multiple of 64. The prices below then sit on
  // the first or last bit of a 64-bit bitmap word: the edge cases of the bit shifts.
  const Price p0 = 1'000'000;
  const std::vector<std::vector<Level>> cases = {
      {{p0, 1}, {p0 + 63, 2}, {p0 + 64, 3}, {p0 + 127, 4}},   // asks, best (lowest) first
      {{p0, 1}, {p0 - 1, 2}, {p0 - 64, 3}, {p0 - 65, 4}},     // bids, best (highest) first
  };
  for (const Side side : {Side::Ask, Side::Bid}) {
    const auto& levels = cases[side == Side::Ask ? 0 : 1];
    OrderBook book;
    for (const Level& level : levels) {
      book.set(side, level.price, level.qty);
    }
    ASSERT_EQ(p0 - book.side_of(side).window_low(), Price{1} << 20);
    EXPECT_EQ(levels_of(book.side_of(side)), levels);
    // Remove from the best outwards: each time the next level is found across a word boundary.
    for (std::size_t k = 0; k < levels.size(); ++k) {
      book.set(side, levels[k].price, 0);
      const std::vector<Level> rest(levels.begin() + static_cast<std::ptrdiff_t>(k) + 1,
                                    levels.end());
      EXPECT_EQ(levels_of(book.side_of(side)), rest);
    }
  }
}

TEST(OrderBook, TopNIsOrderedBestFirst) {
  OrderBook book;
  for (Price p = 100; p < 110; ++p) {
    book.set(Side::Bid, p, p);
    book.set(Side::Ask, p + 100, p);
  }
  std::array<Level, 3> top{};
  ASSERT_EQ(book.bids().top(top), 3U);
  EXPECT_EQ(top[0], (Level{109, 109}));
  EXPECT_EQ(top[2], (Level{107, 107}));
  ASSERT_EQ(book.asks().top(top), 3U);
  EXPECT_EQ(top[0], (Level{200, 100}));
  EXPECT_EQ(top[2], (Level{202, 102}));

  std::array<Level, 50> all{};
  EXPECT_EQ(book.bids().top(all), 10U);  // fewer levels than asked for
}

TEST(OrderBook, FarLevelsOutsideTheWindow) {
  OrderBook book(small_window(64));  // window of 64 ticks around the first price
  book.set(Side::Bid, 1000, 1);
  book.set(Side::Bid, 10, 2);         // far below the window
  book.set(Side::Bid, 5, 3);          // further below
  EXPECT_EQ(book.bids().far_count(), 2U);
  EXPECT_EQ(levels_of(book.bids()), (std::vector<Level>{{1000, 1}, {10, 2}, {5, 3}}));
  EXPECT_EQ(book.bids().qty_at(10), 2);

  book.set(Side::Bid, 10, 4);  // change a far level
  EXPECT_EQ(book.bids().qty_at(10), 4);
  book.set(Side::Bid, 5, 0);   // remove a far level
  EXPECT_EQ(levels_of(book.bids()), (std::vector<Level>{{1000, 1}, {10, 4}}));
}

TEST(OrderBook, FarLevelBecomesBestAndWindowRecenters) {
  OrderBook book(small_window(64));
  book.set(Side::Ask, 1000, 1);
  book.set(Side::Ask, 5000, 2);  // far above
  EXPECT_EQ(book.asks().recenters(), 0U);
  book.set(Side::Ask, 1000, 0);  // the far level is now the best: the window moves to it
  EXPECT_EQ(*book.best_ask(), (Level{5000, 2}));
  EXPECT_GE(book.asks().recenters(), 1U);
  EXPECT_EQ(book.asks().far_count(), 0U);
  EXPECT_EQ(levels_of(book.asks()), (std::vector<Level>{{5000, 2}}));
}

TEST(OrderBook, DriftingPriceRecentersAndKeepsEveryLevel) {
  OrderBook book(small_window(256));
  test::ReferenceBook ref;
  // Bids walk upwards by 1 tick at a time, far past the 256-tick window.
  for (Price p = 1'000; p < 3'000; ++p) {
    book.set(Side::Bid, p, p % 7 + 1);
    ref.set(Side::Bid, p, p % 7 + 1);
    if (p % 3 == 0) {
      book.set(Side::Bid, p - 50, 0);
      ref.set(Side::Bid, p - 50, 0);
    }
  }
  EXPECT_GT(book.bids().recenters(), 3U);
  EXPECT_EQ(levels_of(book.bids()), ref.levels(Side::Bid));
}

TEST(OrderBook, ApplySnapshotRowsResetTheBook) {
  OrderBook book;
  book.apply(make_update(1, Side::Bid, 99, 5));  // before any snapshot: skipped
  EXPECT_EQ(book.skipped_updates(), 1U);
  EXPECT_TRUE(book.bids().empty());

  book.apply(make_update(2, Side::Bid, 100, 1, kFlagSnapshot));
  book.apply(make_update(3, Side::Ask, 101, 2, kFlagSnapshot));
  EXPECT_EQ(book.state_flags(), OrderBook::kStarted | OrderBook::kInSnapshot);
  book.apply(make_update(4, Side::Bid, 100, 0));  // normal update
  book.apply(make_update(5, Side::Bid, 98, 3));
  EXPECT_EQ(book.state_flags(), OrderBook::kStarted);
  EXPECT_EQ(*book.best_bid(), (Level{98, 3}));

  // A new snapshot (e.g. after the exchange connection was reset) replaces everything.
  book.apply(make_update(6, Side::Ask, 200, 7, kFlagSnapshot));
  EXPECT_TRUE(book.bids().empty());
  EXPECT_EQ(levels_of(book.asks()), (std::vector<Level>{{200, 7}}));
}

TEST(OrderBook, CrossedBookIsDetected) {
  OrderBook book;
  book.set(Side::Bid, 100, 1);
  book.set(Side::Ask, 101, 1);
  EXPECT_FALSE(book.crossed());
  book.set(Side::Bid, 101, 1);
  EXPECT_TRUE(book.crossed());
}

TEST(OrderBook, SaveLoadHashAndEquality) {
  const auto stream = test::random_stream({.updates = 5'000, .seed = 7});
  OrderBook a;
  for (const auto& u : stream) a.apply(u);

  BookSnapshot snap;
  a.save(snap);
  OrderBook b(small_window(128));  // a different window: equality is about levels only
  b.load(snap);
  EXPECT_TRUE(a == b);
  EXPECT_EQ(a.hash(), b.hash());

  b.set(Side::Ask, snap.asks.back().price, snap.asks.back().qty + 1);
  EXPECT_FALSE(a == b);
  EXPECT_NE(a.hash(), b.hash());
}

// The main correctness check: random updates against the std::map reference, with windows from
// tiny (constant re-centering, many far levels) to the production size.
class OrderBookVsReference : public ::testing::TestWithParam<std::size_t> {};

TEST_P(OrderBookVsReference, MatchesReferenceAfterEveryUpdate) {
  for (std::uint64_t seed = 1; seed <= 3; ++seed) {
    const auto stream = test::random_stream({.updates = 30'000, .seed = seed});
    OrderBook book(OrderBook::Config{GetParam(), 64});
    test::ReferenceBook ref;
    std::array<Level, 10> top{};
    for (std::size_t i = 0; i < stream.size(); ++i) {
      book.apply(stream[i]);
      ref.apply(stream[i]);
      // Top 10 after every update, full depth every 1000 updates.
      for (const Side side : {Side::Bid, Side::Ask}) {
        const auto expected = ref.levels(side);
        const std::size_t n = book.side_of(side).top(top);
        ASSERT_EQ(n, std::min<std::size_t>(10, expected.size())) << "update " << i;
        for (std::size_t k = 0; k < n; ++k) {
          ASSERT_EQ(top[k], expected[k]) << "update " << i << " level " << k;
        }
        ASSERT_EQ(book.side_of(side).level_count(), expected.size());
        if (i % 1000 == 0) {
          ASSERT_EQ(levels_of(book.side_of(side)), expected) << "update " << i;
        }
      }
    }
  }
}

INSTANTIATE_TEST_SUITE_P(WindowSizes, OrderBookVsReference,
                         ::testing::Values(64, 256, 4096, std::size_t{1} << 21));

TEST(OrderBook, NoHeapAllocationWhileApplyingUpdates) {
  const auto stream = test::random_stream({.updates = 50'000, .seed = 3});
  OrderBook book;  // all memory is allocated here
  const std::size_t before = allocation_count();
  for (const auto& u : stream) {
    book.apply(u);
  }
  const auto best = book.best_bid();
  EXPECT_EQ(allocation_count() - before, 0U);
  EXPECT_TRUE(best.has_value());
}

}  // namespace
}  // namespace mdfeed
