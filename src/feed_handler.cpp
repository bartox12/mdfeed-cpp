#include "mdfeed/feed_handler.hpp"

#include <algorithm>

namespace mdfeed {

const char* to_string(FeedState state) noexcept {
  switch (state) {
    case FeedState::Synced:
      return "SYNCED";
    case FeedState::GapDetected:
      return "GAP_DETECTED";
    case FeedState::Recovering:
      return "RECOVERING";
  }
  return "?";
}

FeedHandler::FeedHandler(OrderBook::Config book_config, std::size_t buffer_capacity)
    : book_(book_config), capacity_(std::max<std::size_t>(buffer_capacity, 1)) {
  buffer_.reserve(capacity_);
}

bool FeedHandler::on_message(const BookUpdate& u) noexcept {
  ++stats_.messages_received;
  if (u.seq <= last_seq_) {
    ++stats_.duplicates;  // already applied (or contained in the snapshot we loaded)
    return false;
  }
  if (state_ != FeedState::Synced) {
    buffer(u);  // keep it until a snapshot tells us where to continue
    return false;
  }
  if (u.seq == last_seq_ + 1) {  // the normal case
    book_.apply(u);
    last_seq_ = u.seq;
    ++stats_.messages_applied;
    return false;
  }
  // seq > expected: messages last_seq_ + 1 .. u.seq - 1 never arrived.
  ++stats_.gaps;
  stats_.missing_at_detection += u.seq - last_seq_ - 1;
  state_ = FeedState::GapDetected;
  buffer(u);
  return true;
}

bool FeedHandler::on_heartbeat(Seq next_seq) noexcept {
  if (state_ != FeedState::Synced || next_seq <= last_seq_ + 1) {
    return false;
  }
  ++stats_.gaps;
  stats_.missing_at_detection += next_seq - last_seq_ - 1;
  state_ = FeedState::GapDetected;
  return true;
}

void FeedHandler::on_snapshot_requested() noexcept {
  if (state_ == FeedState::GapDetected) {
    state_ = FeedState::Recovering;
    ++stats_.snapshots_requested;
  }
}

bool FeedHandler::on_snapshot(const BookSnapshot& snapshot) noexcept {
  if (state_ == FeedState::Synced) {
    return false;  // nobody asked for it
  }
  if (snapshot.seq < last_seq_) {
    // Older than what we had already applied before the gap: useless. Keep our book, ask again.
    ++stats_.snapshots_insufficient;
    state_ = FeedState::GapDetected;
    return true;
  }
  book_.load(snapshot);
  last_seq_ = snapshot.seq;
  ++stats_.snapshots_applied;

  // Replay the buffer: skip what the snapshot already contains, stop at the first hole.
  std::size_t i = 0;
  for (; i < buffer_.size(); ++i) {
    const BookUpdate& u = buffer_[i];
    if (u.seq <= last_seq_) {
      continue;
    }
    if (u.seq != last_seq_ + 1) {
      break;  // hole between the snapshot (or an earlier message) and this one
    }
    book_.apply(u);
    last_seq_ = u.seq;
    ++stats_.messages_applied;
  }

  if (i == buffer_.size()) {
    buffer_.clear();
    state_ = FeedState::Synced;
    ++stats_.recoveries;
    return false;
  }
  // Not enough: drop what was used (no allocation, the elements just move to the front)
  // and ask for a newer snapshot.
  buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(i));
  ++stats_.snapshots_insufficient;
  state_ = FeedState::GapDetected;
  return true;
}

void FeedHandler::buffer(const BookUpdate& u) noexcept {
  if (buffer_.size() == capacity_) {
    // Out of room. Emptying it is safe: the next snapshot will be newer than everything we
    // drop, and if it is not, the seq check in on_snapshot finds the hole and asks again.
    buffer_.clear();
    ++stats_.buffer_overflows;
  }
  buffer_.push_back(u);
  ++stats_.buffered;
  stats_.buffer_high_water = std::max(stats_.buffer_high_water, buffer_.size());
}

}  // namespace mdfeed
