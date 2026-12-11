// Feed handler: receives the UDP feed, checks sequence numbers, recovers from gaps with a TCP
// snapshot, and keeps the order book.
//
//   handler --checkpoints results/cp.bin --json results/handler.json
//
// The logic lives in FeedHandler (src/feed_handler.cpp); this file only does the I/O:
//   loop: read up to 64 UDP packets -> hand every update to FeedHandler
//         if FeedHandler asked for a snapshot -> fetch it over TCP -> hand it over
//         stop after the publisher's end-of-session heartbeat once we are in sync
#include <array>
#include <csignal>
#include <cstring>
#include <iostream>
#include <vector>

#include "checkpoint.hpp"
#include "cli.hpp"
#include "mdfeed/feed_handler.hpp"
#include "mdfeed/net.hpp"
#include "mdfeed/stats.hpp"

namespace {
volatile std::sig_atomic_t g_stop = 0;
extern "C" void on_signal(int /*signal*/) { g_stop = 1; }
}  // namespace

namespace mdfeed {
namespace {

// Asks the snapshot server for the book over one persistent TCP connection.
class SnapshotClient {
 public:
  SnapshotClient(std::string host, std::uint16_t port) : host_(std::move(host)), port_(port) {}

  // Blocking: request, then read header and levels. On any error the connection is dropped
  // and false is returned; the caller simply tries again a little later.
  bool fetch(BookSnapshot& out) {
    try {
      if (!socket_.valid()) {
        socket_ = net::tcp_connect(host_, port_);
        net::set_recv_timeout_ms(socket_, 2000);
      }
      std::array<std::byte, sizeof(SnapshotRequest)> request{};
      store(request, SnapshotRequest{});
      net::send_all(socket_, request);

      std::array<std::byte, sizeof(SnapshotHeader)> head{};
      if (!net::recv_all(socket_, head)) throw std::runtime_error("server closed the connection");
      const auto header = load<SnapshotHeader>(head);
      if (header.magic != kSnapshotMagic) throw std::runtime_error("bad snapshot header");

      bytes_.resize((static_cast<std::size_t>(header.n_bids) + header.n_asks) * sizeof(WireLevel));
      if (!net::recv_all(socket_, bytes_)) throw std::runtime_error("server closed the connection");
      out.seq = header.seq;
      out.book_flags = header.book_flags;
      out.bids.resize(header.n_bids);  // capacity is reused between snapshots
      out.asks.resize(header.n_asks);
      std::memcpy(out.bids.data(), bytes_.data(), header.n_bids * sizeof(WireLevel));
      std::memcpy(out.asks.data(), bytes_.data() + header.n_bids * sizeof(WireLevel),
                  header.n_asks * sizeof(WireLevel));
      bytes_received_ += sizeof(SnapshotHeader) + bytes_.size();
      return true;
    } catch (const std::exception& e) {
      std::cerr << "handler: snapshot fetch failed: " << e.what() << "\n";
      socket_.reset();
      return false;
    }
  }

  [[nodiscard]] std::uint64_t bytes_received() const noexcept { return bytes_received_; }

 private:
  std::string host_;
  std::uint16_t port_;
  net::Socket socket_;
  std::vector<std::byte> bytes_;
  std::uint64_t bytes_received_ = 0;
};

int run(const cli::Args& args) {
  net::ignore_sigpipe();
  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);

  const bool multicast = !args.has("unicast");
  net::UdpChannel channel;
  channel.multicast = multicast;
  channel.address = args.str("group", multicast ? "239.255.0.1" : "127.0.0.1");
  channel.port = static_cast<std::uint16_t>(args.u64("port", 30001));
  channel.interface_ip = args.str("iface", "127.0.0.1");
  const auto idle_timeout_ns = args.u64("idle-timeout-ms", 10'000) * 1'000'000;
  const std::uint64_t checkpoint_every = args.u64("checkpoint-every", 1'000'000);
  const bool checkpoints_on = args.has("checkpoints");
  // One bit per seq number: which messages ever arrived (to count real losses at the end).
  const std::uint64_t max_seq = args.u64("max-seq", 128'000'000);

  net::Socket udp = net::udp_receiver(channel, static_cast<int>(args.u64("rcvbuf", 8U << 20)));
  net::set_nonblocking(udp);
  SnapshotClient snapshots(args.str("snapshot-host", "127.0.0.1"),
                           static_cast<std::uint16_t>(args.u64("snapshot-port", 30003)));
  FeedHandler feed(OrderBook::Config{}, args.u64("buffer", 1U << 20));
  std::cerr << "handler: listening on " << channel.address << ":" << channel.port
            << (multicast ? " (multicast via " + channel.interface_ip + ")" : " (unicast)")
            << ", receive buffer " << net::recv_buffer_size(udp) << " bytes\n";

  std::vector<std::uint64_t> received((max_seq + 63) / 64, 0);
  std::vector<Checkpoint> checkpoints;
  checkpoints.reserve(1U << 20);
  std::vector<std::uint64_t> recovery_ns;
  recovery_ns.reserve(1U << 20);
  BookSnapshot snapshot;
  std::array<std::byte, 2048> packet{};

  std::uint64_t packets = 0, bad_packets = 0, heartbeats = 0, fetch_failures = 0;
  std::uint64_t gap_start = 0, first_packet = 0, last_packet = 0, next_periodic = checkpoint_every;
  bool need_snapshot = false, end_seen = false, timed_out = false;
  Seq end_next = 0;
  const auto checkpoint = [&](CheckpointKind kind) {
    if (checkpoints_on) checkpoints.push_back({feed.last_seq(), feed.book().hash(), kind, 0});
  };

  while (g_stop == 0) {
    // 1. Read what has arrived (at most 64 packets, so a recovery is never delayed for long).
    bool got_any = false;
    for (int k = 0; k < 64; ++k) {
      const auto n = net::try_recv(udp, packet);
      if (!n) break;
      got_any = true;
      last_packet = now_ns();
      if (first_packet == 0) first_packet = last_packet;
      ++packets;
      const auto view = decode_packet(std::span<const std::byte>(packet.data(), *n));
      if (!view) {
        ++bad_packets;
        continue;
      }
      const FeedState before = feed.state();
      if (view->header.count == 0) {  // heartbeat
        ++heartbeats;
        if ((view->header.flags & kPacketEndOfSession) != 0) {
          end_seen = true;
          end_next = view->header.first_seq;
        }
        need_snapshot = feed.on_heartbeat(view->header.first_seq) || need_snapshot;
      } else {
        for (std::size_t i = 0; i < view->header.count; ++i) {
          const BookUpdate u = view->update(i);
          if (u.seq < max_seq) received[u.seq / 64] |= std::uint64_t{1} << (u.seq % 64);
          need_snapshot = feed.on_message(u) || need_snapshot;
        }
      }
      if (before == FeedState::Synced && feed.state() != FeedState::Synced) {
        gap_start = now_ns();  // recovery time is measured from here
      }
      if (feed.state() == FeedState::Synced && feed.last_seq() >= next_periodic) {
        checkpoint(kPeriodic);
        next_periodic += checkpoint_every;
      }
    }

    // 2. Recover if needed: GAP_DETECTED -> RECOVERING -> (SYNCED or GAP_DETECTED again).
    if (need_snapshot) {
      feed.on_snapshot_requested();
      if (snapshots.fetch(snapshot)) {
        need_snapshot = feed.on_snapshot(snapshot);
        if (!need_snapshot) {
          recovery_ns.push_back(now_ns() - gap_start);
          checkpoint(kAfterRecovery);
        }
      } else {
        ++fetch_failures;
      }
    }

    // 3. Finished? The publisher said "next seq would be end_next" and we have everything.
    if (end_seen && feed.state() == FeedState::Synced && feed.last_seq() + 1 >= end_next) break;

    // 4. Nothing to do: wait for the next packet (briefly, if a snapshot is still needed).
    if (!got_any) {
      const bool readable = net::wait_readable(udp, need_snapshot ? 1 : 100);
      if (!readable && first_packet != 0 && now_ns() - last_packet > idle_timeout_ns) {
        std::cerr << "handler: no data for " << idle_timeout_ns / 1'000'000 << " ms, stopping\n";
        timed_out = true;
        break;
      }
    }
  }
  checkpoint(kFinal);
  const double seconds = static_cast<double>(last_packet - first_packet) / 1e9;

  // Messages that never arrived over UDP (whether dropped on purpose or lost by the kernel).
  std::uint64_t never_received = 0;
  const Seq last = end_seen ? end_next - 1 : feed.last_seq();
  for (Seq s = 1; s <= last && s < max_seq; ++s) {
    never_received += ((received[s / 64] >> (s % 64)) & 1U) == 0 ? 1 : 0;
  }
  if (checkpoints_on) write_checkpoints(args.str("checkpoints"), checkpoints);

  std::vector<std::uint64_t> recovery_us;
  for (const auto ns : recovery_ns) recovery_us.push_back(ns / 1000);
  const FeedStats& s = feed.stats();
  const auto best_bid = feed.book().best_bid();
  const auto best_ask = feed.book().best_ask();
  cli::emit(args, cli::Json()
                      .add("program", "handler")
                      .add("transport", multicast ? "multicast" : "unicast")
                      .add("receive_buffer_bytes", net::recv_buffer_size(udp))
                      .add("finished_cleanly",
                           end_seen && !timed_out && feed.state() == FeedState::Synced)
                      .add("state", to_string(feed.state()))
                      .add("last_seq", feed.last_seq())
                      .add("publisher_last_seq", last)
                      .add("seconds_first_to_last_packet", seconds)
                      .add("packets", packets)
                      .add("bad_packets", bad_packets)
                      .add("heartbeats", heartbeats)
                      .add("messages_received", s.messages_received)
                      .add("messages_never_received", never_received)
                      .add("messages_applied", s.messages_applied)
                      .add("duplicates", s.duplicates)
                      .add("gaps", s.gaps)
                      .add("missing_at_detection", s.missing_at_detection)
                      .add("snapshots_requested", s.snapshots_requested)
                      .add("snapshots_applied", s.snapshots_applied)
                      .add("snapshots_insufficient", s.snapshots_insufficient)
                      .add("snapshot_fetch_failures", fetch_failures)
                      .add("snapshot_bytes_received", snapshots.bytes_received())
                      .add("recoveries", s.recoveries)
                      .add("recovery_us", summarize(recovery_us))
                      .add("buffer_high_water", static_cast<std::uint64_t>(s.buffer_high_water))
                      .add("buffer_overflows", s.buffer_overflows)
                      .add("checkpoints", static_cast<std::uint64_t>(checkpoints.size()))
                      .add("best_bid", best_bid ? best_bid->price : 0)
                      .add("best_ask", best_ask ? best_ask->price : 0)
                      .add("book_hash", std::to_string(feed.book().hash())));
  return 0;
}

}  // namespace
}  // namespace mdfeed

int main(int argc, char** argv) {
  try {
    return mdfeed::run(mdfeed::cli::Args(argc, argv));
  } catch (const std::exception& e) {
    std::cerr << "handler: " << e.what() << "\n";
    return 1;
  }
}
