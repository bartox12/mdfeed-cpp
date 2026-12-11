// Publisher: plays the exchange. Reads the day file and sends every update over UDP multicast,
// packed into packets of up to 45 updates. Optionally drops packets on purpose.
//
// Every packet is first sent over TCP to the snapshot server (the exchange's own, lossless copy
// of the feed), then over UDP to the subscribers (lossy).
//
//   publisher --input data/BTCUSDT_2026-11-01.bin --drop-rate 0.001 --speed 0
//
//   --speed 0      as fast as possible (default)
//   --speed 1      real time (the exchange timestamps); --speed 100 = 100x faster than real time
//   --rate N       at most N updates per second (0 = no limit)
//   --limit N      only the first N updates
//
// Pacing works per packet: while the next update is not due yet, updates collect in the packet;
// once we are more than kPacingSlackNs ahead of the schedule, the packet is sent and we sleep.
#include <array>
#include <chrono>
#include <iostream>
#include <random>
#include <thread>

#include "cli.hpp"
#include "mdfeed/day_file.hpp"
#include "mdfeed/net.hpp"
#include "mdfeed/stats.hpp"

namespace mdfeed {
namespace {

// Being ahead of schedule by less than this is not worth a sleep (a sleep often lasts ~50 us
// longer than asked): keep filling the packet instead.
constexpr std::uint64_t kPacingSlackNs = 50'000;

net::Socket connect_with_retry(const std::string& host, std::uint16_t port, int seconds) {
  for (int attempt = 0;; ++attempt) {
    try {
      return net::tcp_connect(host, port);
    } catch (const std::system_error&) {
      if (attempt >= seconds * 10) throw;  // the snapshot server is not up
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
}

void sleep_until_ns(std::uint64_t target) {
  const std::uint64_t now = now_ns();
  if (target > now) {
    std::this_thread::sleep_for(std::chrono::nanoseconds(target - now));
  }
}

int run(const cli::Args& args) {
  net::ignore_sigpipe();
  const bool multicast = !args.has("unicast");
  net::UdpChannel channel;
  channel.multicast = multicast;
  channel.address = args.str("group", multicast ? "239.255.0.1" : "127.0.0.1");
  channel.port = static_cast<std::uint16_t>(args.u64("port", 30001));
  channel.interface_ip = args.str("iface", "127.0.0.1");
  const double drop_rate = args.num("drop-rate", 0.0);
  const double speed = args.num("speed", 0.0);
  const double rate = args.num("rate", 0.0);
  const std::uint64_t limit = args.u64("limit", 0);

  DayFileReader reader(args.required("input"));
  net::Socket udp = net::udp_sender(channel, static_cast<int>(args.u64("ttl", 1)));
  net::Socket ingest;  // TCP to the snapshot server
  if (!args.has("no-snapshot-feed")) {
    ingest =
        connect_with_retry(args.str("snapshot-host", "127.0.0.1"),
                           static_cast<std::uint16_t>(args.u64("snapshot-ingest-port", 30002)), 10);
  }

  std::mt19937_64 rng(args.u64("seed", 1));
  std::bernoulli_distribution drop(drop_rate);  // true with probability drop_rate

  std::vector<BookUpdate> chunk(1U << 16);
  std::array<BookUpdate, kMaxUpdatesPerPacket> batch{};
  std::size_t batch_size = 0;
  std::array<std::byte, kMaxPacketBytes> packet{};
  std::uint64_t sent_packets = 0, dropped_packets = 0, dropped_messages = 0, messages = 0;
  std::uint64_t heartbeats = 0, send_retries = 0;
  Seq last_seq = 0;

  const auto send_packet = [&](std::size_t bytes, bool may_drop) {
    const std::span<const std::byte> data(packet.data(), bytes);
    if (may_drop && drop(rng)) {
      ++dropped_packets;
      dropped_messages += batch_size;
      return;
    }
    send_retries += net::send_datagram(udp, data);
    ++sent_packets;
  };
  const auto flush = [&] {
    if (batch_size == 0) return;
    const std::size_t bytes =
        encode_packet(packet, batch[0].seq, 0, std::span(batch.data(), batch_size));
    if (ingest.valid()) {
      net::send_all(ingest, std::span<const std::byte>(packet.data(), bytes));  // never dropped
    }
    send_packet(bytes, true);
    batch_size = 0;
  };
  const auto heartbeat = [&](std::uint16_t flags) {
    const std::size_t bytes = encode_packet(packet, last_seq + 1, flags, {});
    send_retries += net::send_datagram(udp, std::span<const std::byte>(packet.data(), bytes));
    ++heartbeats;
  };

  const std::uint64_t wall_start = now_ns();
  std::int64_t first_ts = -1;
  bool done = false;
  while (!done) {
    const std::size_t n = reader.read(chunk);
    if (n == 0) break;
    for (std::size_t i = 0; i < n; ++i) {
      const BookUpdate& u = chunk[i];
      if (limit != 0 && messages >= limit) {
        done = true;
        break;
      }
      // Pacing: when is this update due? Flush what we have and wait, sending heartbeats.
      std::uint64_t due = 0;
      if (speed > 0) {
        if (first_ts < 0) first_ts = u.ts_us;
        due = wall_start +
              static_cast<std::uint64_t>(static_cast<double>(u.ts_us - first_ts) * 1000.0 / speed);
      } else if (rate > 0) {
        due = wall_start + static_cast<std::uint64_t>(static_cast<double>(messages) * 1e9 / rate);
      }
      if (due > now_ns() + kPacingSlackNs) {
        flush();
        while (due > now_ns() + 100'000'000) {  // idle for more than 100 ms: say we are alive
          sleep_until_ns(now_ns() + 100'000'000);
          heartbeat(0);
        }
        sleep_until_ns(due);
      }
      batch[batch_size++] = u;
      last_seq = u.seq;
      ++messages;
      if (batch_size == kMaxUpdatesPerPacket) flush();
    }
  }
  flush();
  const double seconds = static_cast<double>(now_ns() - wall_start) / 1e9;
  // End of session, repeated because UDP may lose it: "the next seq would be last_seq + 1".
  for (int i = 0; i < 5; ++i) {
    heartbeat(kPacketEndOfSession);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }

  cli::emit(args, cli::Json()
                      .add("program", "publisher")
                      .add("transport", multicast ? "multicast" : "unicast")
                      .add("address", channel.address)
                      .add("port", static_cast<std::uint64_t>(channel.port))
                      .add("drop_rate", drop_rate)
                      .add("speed", speed)
                      .add("messages", messages)
                      .add("last_seq", last_seq)
                      .add("packets_sent", sent_packets)
                      .add("packets_dropped", dropped_packets)
                      .add("messages_dropped", dropped_messages)
                      .add("heartbeats", heartbeats)
                      .add("send_retries_enobufs", send_retries)
                      .add("seconds", seconds)
                      .add("messages_per_second", static_cast<double>(messages) / seconds));
  return 0;
}

}  // namespace
}  // namespace mdfeed

int main(int argc, char** argv) {
  try {
    return mdfeed::run(mdfeed::cli::Args(argc, argv));
  } catch (const std::exception& e) {
    std::cerr << "publisher: " << e.what() << "\n";
    return 1;
  }
}
