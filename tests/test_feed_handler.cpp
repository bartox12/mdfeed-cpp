// Gap detection and recovery, simulated without any network: we decide which messages "arrive"
// and play the snapshot server ourselves with a reference book.
#include <gtest/gtest.h>

#include <random>
#include <vector>

#include "mdfeed/feed_handler.hpp"
#include "test_util.hpp"

namespace mdfeed {
namespace {

using test::make_update;

// Stream used by the hand-written cases: an exchange snapshot (seq 1-4), then updates 5-20.
std::vector<BookUpdate> small_stream() {
  std::vector<BookUpdate> s = {
      make_update(1, Side::Bid, 100, 10, kFlagSnapshot),
      make_update(2, Side::Bid, 99, 20, kFlagSnapshot),
      make_update(3, Side::Ask, 101, 30, kFlagSnapshot),
      make_update(4, Side::Ask, 102, 40, kFlagSnapshot),
  };
  for (Seq seq = 5; seq <= 20; ++seq) {
    const bool bid = seq % 2 == 1;
    s.push_back(make_update(seq, bid ? Side::Bid : Side::Ask,
                            bid ? 100 - Price(seq % 4) : 101 + Price(seq % 4),
                            static_cast<std::uint32_t>(seq % 3 == 0 ? 0 : seq)));
  }
  return s;
}

// The snapshot server: the book after the first `upto` messages of the stream.
BookSnapshot snapshot_at(const std::vector<BookUpdate>& stream, Seq upto) {
  OrderBook book;
  for (Seq i = 0; i < upto; ++i) book.apply(stream[i]);
  BookSnapshot s;
  book.save(s);
  s.seq = upto;
  return s;
}

OrderBook book_at(const std::vector<BookUpdate>& stream, Seq upto) {
  OrderBook book;
  for (Seq i = 0; i < upto; ++i) book.apply(stream[i]);
  return book;
}

// Delivers the messages with seq numbers from..to; none of them may trigger a snapshot request.
void deliver(FeedHandler& h, const std::vector<BookUpdate>& stream, Seq from, Seq to) {
  for (Seq seq = from; seq <= to; ++seq) {
    EXPECT_FALSE(h.on_message(stream[seq - 1])) << "seq " << seq;
  }
}

TEST(FeedHandler, InOrderMessagesAreApplied) {
  const auto s = small_stream();
  FeedHandler h;
  deliver(h, s, 1, 20);
  EXPECT_EQ(h.state(), FeedState::Synced);
  EXPECT_EQ(h.last_seq(), 20U);
  EXPECT_EQ(h.stats().messages_applied, 20U);
  EXPECT_TRUE(h.book() == book_at(s, 20));
}

TEST(FeedHandler, DuplicatesAreIgnored) {
  const auto s = small_stream();
  FeedHandler h;
  deliver(h, s, 1, 10);
  EXPECT_FALSE(h.on_message(s[7]));  // seq 8 again
  EXPECT_FALSE(h.on_message(s[0]));  // seq 1 again
  EXPECT_EQ(h.stats().duplicates, 2U);
  EXPECT_EQ(h.last_seq(), 10U);
  EXPECT_TRUE(h.book() == book_at(s, 10));
}

TEST(FeedHandler, GapIsDetectedAndRecoveredFromSnapshot) {
  const auto s = small_stream();
  FeedHandler h;
  deliver(h, s, 1, 5);
  // 6 and 7 are lost. 8 arrives: gap.
  EXPECT_TRUE(h.on_message(s[7]));
  EXPECT_EQ(h.state(), FeedState::GapDetected);
  EXPECT_EQ(h.stats().gaps, 1U);
  EXPECT_EQ(h.stats().missing_at_detection, 2U);
  h.on_snapshot_requested();
  EXPECT_EQ(h.state(), FeedState::Recovering);
  deliver(h, s, 9, 12);  // buffered while we wait
  EXPECT_EQ(h.buffered_now(), 5U);
  EXPECT_EQ(h.last_seq(), 5U);

  // The server has processed everything up to 8.
  EXPECT_FALSE(h.on_snapshot(snapshot_at(s, 8)));
  EXPECT_EQ(h.state(), FeedState::Synced);
  EXPECT_EQ(h.last_seq(), 12U);
  EXPECT_EQ(h.buffered_now(), 0U);
  EXPECT_TRUE(h.book() == book_at(s, 12));

  deliver(h, s, 13, 20);  // and back to normal
  EXPECT_TRUE(h.book() == book_at(s, 20));
  EXPECT_EQ(h.stats().recoveries, 1U);
}

TEST(FeedHandler, SnapshotTooOldLeadsToAnotherRequest) {
  const auto s = small_stream();
  FeedHandler h;
  deliver(h, s, 1, 5);
  EXPECT_TRUE(h.on_message(s[7]));  // seq 8, gap 6-7
  h.on_snapshot_requested();
  // The server is behind: its snapshot is at seq 6, but we have nothing for seq 7.
  EXPECT_TRUE(h.on_snapshot(snapshot_at(s, 6)));
  EXPECT_EQ(h.state(), FeedState::GapDetected);
  EXPECT_EQ(h.stats().snapshots_insufficient, 1U);
  h.on_snapshot_requested();
  EXPECT_FALSE(h.on_snapshot(snapshot_at(s, 7)));
  EXPECT_EQ(h.state(), FeedState::Synced);
  EXPECT_EQ(h.last_seq(), 8U);
  EXPECT_TRUE(h.book() == book_at(s, 8));
}

TEST(FeedHandler, SnapshotOlderThanAppliedStateIsNotLoaded) {
  const auto s = small_stream();
  FeedHandler h;
  deliver(h, s, 1, 10);
  EXPECT_TRUE(h.on_message(s[12]));  // seq 13, gap 11-12
  h.on_snapshot_requested();
  EXPECT_TRUE(h.on_snapshot(snapshot_at(s, 7)));  // older than seq 10 we already have
  EXPECT_EQ(h.last_seq(), 10U);
  EXPECT_TRUE(h.book() == book_at(s, 10));  // our book was kept
}

TEST(FeedHandler, HoleInBufferAfterSnapshotLeadsToAnotherRequest) {
  const auto s = small_stream();
  FeedHandler h;
  deliver(h, s, 1, 5);
  EXPECT_TRUE(h.on_message(s[7]));  // seq 8 (6-7 lost)
  h.on_snapshot_requested();
  EXPECT_FALSE(h.on_message(s[8]));               // 9
  EXPECT_FALSE(h.on_message(s[10]));              // 11 (10 lost during the recovery)
  EXPECT_FALSE(h.on_message(s[11]));              // 12
  EXPECT_TRUE(h.on_snapshot(snapshot_at(s, 8)));  // applies 9, then stops at the hole
  EXPECT_EQ(h.last_seq(), 9U);
  EXPECT_EQ(h.buffered_now(), 2U);
  h.on_snapshot_requested();
  EXPECT_FALSE(h.on_snapshot(snapshot_at(s, 10)));
  EXPECT_EQ(h.last_seq(), 12U);
  EXPECT_TRUE(h.book() == book_at(s, 12));
}

TEST(FeedHandler, SnapshotNewerThanTheWholeBuffer) {
  const auto s = small_stream();
  FeedHandler h;
  deliver(h, s, 1, 5);
  EXPECT_TRUE(h.on_message(s[7]));  // 8
  h.on_snapshot_requested();
  EXPECT_FALSE(h.on_snapshot(snapshot_at(s, 15)));  // the server is ahead of us
  EXPECT_EQ(h.last_seq(), 15U);
  deliver(h, s, 9, 15);  // these arrive late: all duplicates now
  EXPECT_EQ(h.stats().duplicates, 7U);
  deliver(h, s, 16, 20);
  EXPECT_TRUE(h.book() == book_at(s, 20));
}

TEST(FeedHandler, HeartbeatRevealsLostLastMessages) {
  const auto s = small_stream();
  FeedHandler h;
  deliver(h, s, 1, 18);              // 19 and 20 lost, nothing else follows
  EXPECT_FALSE(h.on_heartbeat(19));  // "next is 19": we are up to date
  EXPECT_TRUE(h.on_heartbeat(21));   // "next is 21": we missed two
  EXPECT_EQ(h.stats().missing_at_detection, 2U);
  h.on_snapshot_requested();
  EXPECT_FALSE(h.on_snapshot(snapshot_at(s, 20)));
  EXPECT_EQ(h.last_seq(), 20U);
  EXPECT_TRUE(h.book() == book_at(s, 20));
}

TEST(FeedHandler, LateJoinerStartsFromASnapshot) {
  const auto s = small_stream();
  FeedHandler h;
  EXPECT_TRUE(h.on_message(s[9]));  // we start listening at seq 10
  h.on_snapshot_requested();
  deliver(h, s, 11, 14);
  EXPECT_FALSE(h.on_snapshot(snapshot_at(s, 11)));
  EXPECT_EQ(h.last_seq(), 14U);
  EXPECT_TRUE(h.book() == book_at(s, 14));
}

TEST(FeedHandler, BufferOverflowStillRecovers) {
  const auto s = small_stream();
  FeedHandler h({}, /*buffer_capacity=*/4);
  deliver(h, s, 1, 5);
  EXPECT_TRUE(h.on_message(s[6]));  // 7 (6 lost)
  h.on_snapshot_requested();
  deliver(h, s, 8, 16);  // 10 messages into a buffer of 4
  EXPECT_GE(h.stats().buffer_overflows, 1U);
  EXPECT_LE(h.buffered_now(), 4U);
  // A snapshot from before the kept messages is not enough ...
  EXPECT_TRUE(h.on_snapshot(snapshot_at(s, 8)));
  // ... a current one is.
  h.on_snapshot_requested();
  EXPECT_FALSE(h.on_snapshot(snapshot_at(s, 15)));
  EXPECT_EQ(h.last_seq(), 16U);
  EXPECT_TRUE(h.book() == book_at(s, 16));
}

TEST(FeedHandler, SnapshotTakenInsideAnExchangeSnapshotContinuesIt) {
  // Exchange snapshot rows 1-10. Our snapshot server answers after row 5, i.e. in the middle of
  // the exchange snapshot. Rows 6-10 must be added to that book, not start a new one. This only
  // works because the snapshot carries the kInSnapshot flag.
  std::vector<BookUpdate> s;
  for (Seq seq = 1; seq <= 10; ++seq) {
    s.push_back(make_update(seq, seq % 2 ? Side::Bid : Side::Ask,
                            seq % 2 ? 100 - Price(seq) : 100 + Price(seq), 1, kFlagSnapshot));
  }
  s.push_back(make_update(11, Side::Bid, 50, 5));
  FeedHandler h;
  deliver(h, s, 1, 2);
  EXPECT_TRUE(h.on_message(s[3]));  // 4 (3 lost)
  h.on_snapshot_requested();
  deliver(h, s, 5, 11);
  EXPECT_FALSE(h.on_snapshot(snapshot_at(s, 5)));
  EXPECT_TRUE(h.book() == book_at(s, 11));
  EXPECT_EQ(h.book().bids().level_count(), 6U);  // 5 snapshot bids + the update
}

// Random streams, random packet sizes, random losses and a snapshot server that lags behind by
// a random amount. After every recovery the book must equal the book rebuilt from scratch.
class RandomLoss : public ::testing::TestWithParam<double> {};

TEST_P(RandomLoss, EveryRecoveryEndsWithTheExactBook) {
  const double drop_rate = GetParam();
  for (std::uint64_t seed = 1; seed <= 3; ++seed) {
    const auto stream = test::random_stream({.updates = 40'000, .seed = seed});
    std::mt19937_64 rng(seed * 1000 + 17);
    std::uniform_real_distribution<double> uni(0.0, 1.0);
    std::uniform_int_distribution<std::size_t> packet_size(1, kMaxUpdatesPerPacket);
    std::uniform_int_distribution<std::size_t> lag(0, 60);

    OrderBook server;  // the snapshot server's book
    std::size_t server_pos = 0;
    OrderBook checker;  // rebuilt independently, for comparison after recoveries
    std::size_t checker_pos = 0;
    FeedHandler h({}, 1 << 12);

    std::size_t pos = 0;  // messages published so far
    const auto snapshot = [&] {
      // The server has seen everything published, minus a random lag (but never goes back).
      const std::size_t target = pos - std::min(pos, lag(rng));
      for (; server_pos < target; ++server_pos) server.apply(stream[server_pos]);
      BookSnapshot snap;
      server.save(snap);
      snap.seq = server_pos;
      return snap;
    };

    bool need_snapshot = false;
    std::uint64_t verified = 0;
    std::uint64_t dropped = 0;  // packets that never arrived
    while (pos < stream.size()) {
      const std::size_t n = std::min(packet_size(rng), stream.size() - pos);
      const std::size_t first = pos;
      pos += n;
      if (uni(rng) >= drop_rate) {  // the packet arrives
        for (std::size_t i = first; i < first + n; ++i) {
          need_snapshot = h.on_message(stream[i]) || need_snapshot;
        }
      } else {
        ++dropped;
      }
      if (need_snapshot) {
        h.on_snapshot_requested();
        need_snapshot = h.on_snapshot(snapshot());
        if (!need_snapshot) {  // recovered: compare with the independently built book
          for (; checker_pos < h.last_seq(); ++checker_pos) checker.apply(stream[checker_pos]);
          ASSERT_TRUE(h.book() == checker) << "seed " << seed << " seq " << h.last_seq();
          ASSERT_EQ(h.book().hash(), checker.hash());
          ++verified;
        }
      }
    }
    // End of session: a heartbeat with the next seq reveals any lost tail.
    need_snapshot = h.on_heartbeat(stream.size() + 1) || need_snapshot;
    if (need_snapshot) {
      for (; server_pos < stream.size(); ++server_pos) server.apply(stream[server_pos]);
      BookSnapshot snap;
      server.save(snap);
      snap.seq = server_pos;
      h.on_snapshot_requested();
      EXPECT_FALSE(h.on_snapshot(snap));  // a complete, current snapshot always suffices
      ++verified;                         // compared with the full book just below
    }
    EXPECT_EQ(h.state(), FeedState::Synced);
    EXPECT_EQ(h.last_seq(), stream.size());
    EXPECT_TRUE(h.book() == book_at(stream, stream.size()));
    EXPECT_EQ(verified, h.stats().recoveries);
    // Every gap needs at least one lost packet, and a lost packet is always noticed. (Whether a
    // packet is lost at all depends on the random numbers: with 0.1% loss and ~1,700 packets per
    // run, a run without any loss is likely, and libstdc++ / libc++ give different sequences.)
    EXPECT_LE(h.stats().gaps, dropped);
    if (dropped > 0) {
      EXPECT_GT(h.stats().gaps, 0U);
    } else {
      EXPECT_EQ(h.stats().gaps, 0U);
    }
  }
}

INSTANTIATE_TEST_SUITE_P(DropRates, RandomLoss, ::testing::Values(0.0, 0.001, 0.01, 0.1, 0.5));

}  // namespace
}  // namespace mdfeed
