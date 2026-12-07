// Sequence-number checking, gap detection and recovery from a snapshot.
//
// This class does no networking: the caller hands it messages, heartbeats and snapshots, and it
// says when a snapshot is needed. That keeps the logic testable without sockets.
//
//            in-order message: apply
//             +------+
//             v      |
//         +--------------+   message or heartbeat   +--------------+  snapshot requested  +------------+
//   ----> |    SYNCED    | -----------------------> | GAP_DETECTED | -------------------> | RECOVERING |
//         +--------------+   with seq > expected    +--------------+                      +------------+
//                ^                                          ^                                   |
//                |       snapshot + buffered messages       | snapshot too old, or a hole       |
//                +----------- cover everything -------------+------- after it in the buffer ----+
//
// While not SYNCED every new message is buffered. A snapshot says "the book after all messages
// up to seq S". The handler loads it, skips buffered messages with seq <= S, applies the rest in
// order, and is SYNCED again if they continue S without a hole.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "mdfeed/message.hpp"
#include "mdfeed/order_book.hpp"

namespace mdfeed {

enum class FeedState : std::uint8_t { Synced, GapDetected, Recovering };

const char* to_string(FeedState state) noexcept;

struct FeedStats {
  std::uint64_t messages_received = 0;       // every update handed to on_message
  std::uint64_t messages_applied = 0;        // applied to the book (live or from the buffer)
  std::uint64_t duplicates = 0;              // seq already applied: ignored
  std::uint64_t gaps = 0;                    // SYNCED -> GAP_DETECTED transitions
  std::uint64_t missing_at_detection = 0;    // sum of (seq - expected) when each gap was found
  std::uint64_t snapshots_requested = 0;
  std::uint64_t snapshots_applied = 0;
  std::uint64_t snapshots_insufficient = 0;  // did not lead back to SYNCED: asked again
  std::uint64_t recoveries = 0;              // returns to SYNCED
  std::uint64_t buffered = 0;                // messages put into the recovery buffer
  std::uint64_t buffer_overflows = 0;        // buffer full: emptied, a newer snapshot will cover it
  std::size_t buffer_high_water = 0;
};

class FeedHandler {
 public:
  explicit FeedHandler(OrderBook::Config book_config = {},
                       std::size_t buffer_capacity = std::size_t{1} << 20);

  // One update from the feed. Returns true when the caller should request a snapshot now.
  [[nodiscard]] bool on_message(const BookUpdate& u) noexcept;

  // A heartbeat says "the next message will have seq = next_seq". If we are behind, the last
  // packets were lost: this is the only way to notice a gap when nothing follows it.
  [[nodiscard]] bool on_heartbeat(Seq next_seq) noexcept;

  // The caller has sent the snapshot request: GAP_DETECTED -> RECOVERING.
  void on_snapshot_requested() noexcept;

  // A snapshot arrived. Returns true if it was not enough and another one is needed.
  [[nodiscard]] bool on_snapshot(const BookSnapshot& snapshot) noexcept;

  [[nodiscard]] FeedState state() const noexcept { return state_; }
  [[nodiscard]] Seq last_seq() const noexcept { return last_seq_; }  // last applied seq
  [[nodiscard]] const OrderBook& book() const noexcept { return book_; }
  [[nodiscard]] const FeedStats& stats() const noexcept { return stats_; }
  [[nodiscard]] std::size_t buffered_now() const noexcept { return buffer_.size(); }

 private:
  void buffer(const BookUpdate& u) noexcept;

  OrderBook book_;
  std::vector<BookUpdate> buffer_;  // capacity reserved up front: no allocation while buffering
  std::size_t capacity_;
  FeedState state_ = FeedState::Synced;
  Seq last_seq_ = 0;  // nothing applied yet: the first expected message is seq 1
  FeedStats stats_;
};

}  // namespace mdfeed
