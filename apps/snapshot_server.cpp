// Snapshot server: the exchange's recovery service.
//
// It receives the complete feed from the publisher over TCP (lossless), keeps its own order
// book, and on request sends a client the whole book plus the seq number it is valid for.
//
//   snapshot_server --ingest-port 30002 --port 30003
//
// One thread, one poll() loop: no locks. Stops on Ctrl-C / SIGTERM and prints a summary.
#include <poll.h>

#include <array>
#include <csignal>
#include <cstring>
#include <iostream>
#include <type_traits>
#include <vector>

#include "cli.hpp"
#include "mdfeed/net.hpp"
#include "mdfeed/order_book.hpp"
#include "mdfeed/stats.hpp"

namespace {
volatile std::sig_atomic_t g_stop = 0;
extern "C" void on_signal(int /*signal*/) { g_stop = 1; }
}  // namespace

namespace mdfeed {
namespace {

static_assert(sizeof(Level) == sizeof(WireLevel) && std::is_trivially_copyable_v<Level>,
              "Level is sent as WireLevel byte for byte");

class Server {
 public:
  explicit Server(const cli::Args& args)
      : ip_(args.str("ip", "127.0.0.1")),
        ingest_listener_(
            net::tcp_listen(ip_, static_cast<std::uint16_t>(args.u64("ingest-port", 30002)))),
        client_listener_(net::tcp_listen(ip_, static_cast<std::uint16_t>(args.u64("port", 30003)))),
        in_(1U << 20) {
    net::set_nonblocking(ingest_listener_);
    net::set_nonblocking(client_listener_);
  }

  void run() {
    std::vector<pollfd> fds;
    while (g_stop == 0) {
      fds.clear();
      fds.push_back({ingest_listener_.fd(), POLLIN, 0});
      fds.push_back({client_listener_.fd(), POLLIN, 0});
      fds.push_back({ingest_.valid() ? ingest_.fd() : -1, POLLIN, 0});  // -1: poll ignores it
      for (const auto& c : clients_) fds.push_back({c.fd(), POLLIN, 0});
      if (::poll(fds.data(), fds.size(), 200) <= 0) continue;  // timeout or a signal

      if ((fds[0].revents & POLLIN) != 0) accept_publisher();
      if ((fds[1].revents & POLLIN) != 0) accept_client();
      if ((fds[2].revents & (POLLIN | POLLHUP)) != 0) drain_ingest();
      for (std::size_t k = clients_.size(); k-- > 0;) {  // backwards: we may erase
        if ((fds[3 + k].revents & (POLLIN | POLLHUP | POLLERR)) != 0) serve(k);
      }
    }
  }

  [[nodiscard]] cli::Json summary() const {
    return cli::Json()
        .add("program", "snapshot_server")
        .add("messages_applied", messages_)
        .add("last_seq", last_seq_)
        .add("ingest_sequence_errors", sequence_errors_)
        .add("publisher_sessions", sessions_)
        .add("snapshots_served", serve_ns_.size())
        .add("levels_per_snapshot_last",
             static_cast<std::uint64_t>(snapshot_.bids.size() + snapshot_.asks.size()))
        .add("bytes_per_snapshot_last", static_cast<std::uint64_t>(out_.size()))
        .add("serve_us", summarize_us(serve_ns_));
  }

 private:
  static LatencySummary summarize_us(const std::vector<std::uint64_t>& ns) {
    std::vector<std::uint64_t> us;
    us.reserve(ns.size());
    for (const auto v : ns) us.push_back(v / 1000);
    return summarize(us);
  }

  void accept_publisher() {
    net::Socket s = net::tcp_accept(ingest_listener_);
    if (!s.valid()) return;
    net::set_nonblocking(s);
    ingest_ = std::move(s);
    book_ = OrderBook{};  // a new session starts from seq 1 with an empty book
    last_seq_ = 0;
    have_ = 0;
    ++sessions_;
  }

  void accept_client() {
    net::Socket s = net::tcp_accept(client_listener_);
    if (!s.valid()) return;
    net::set_recv_timeout_ms(s, 2000);
    clients_.push_back(std::move(s));
  }

  // Reads everything the publisher has sent so far and applies complete packets to the book.
  void drain_ingest() {
    while (ingest_.valid() && have_ < in_.size()) {
      const auto n = net::try_recv(ingest_, std::span(in_).subspan(have_));
      if (!n) break;  // nothing more right now
      if (*n == 0) {  // the publisher closed the connection; keep serving the last book
        ingest_.reset();
        break;
      }
      have_ += *n;
      std::size_t used = 0;
      while (have_ - used >= sizeof(PacketHeader)) {
        const auto header = load<PacketHeader>(std::span(in_).subspan(used));
        const std::size_t size = sizeof(PacketHeader) + header.count * sizeof(BookUpdate);
        if (have_ - used < size) break;  // the rest of this packet has not arrived yet
        const auto view = decode_packet(std::span(in_).subspan(used, size));
        if (!view) {
          std::cerr << "snapshot_server: malformed packet from publisher, closing\n";
          ingest_.reset();
          return;
        }
        for (std::size_t i = 0; i < view->header.count; ++i) {
          const BookUpdate u = view->update(i);
          if (u.seq != last_seq_ + 1) ++sequence_errors_;  // cannot happen over TCP
          book_.apply(u);
          last_seq_ = u.seq;
          ++messages_;
        }
        used += size;
      }
      std::memmove(in_.data(), in_.data() + used, have_ - used);  // keep the partial packet
      have_ -= used;
    }
  }

  void serve(std::size_t k) {
    std::array<std::byte, sizeof(SnapshotRequest)> req{};
    bool ok = false;
    try {
      ok = net::recv_all(clients_[k], req) &&
           load<SnapshotRequest>(req).magic == kSnapshotRequestMagic;
      if (ok) {
        const std::uint64_t t0 = now_ns();
        drain_ingest();  // be as current as possible
        book_.save(snapshot_);
        SnapshotHeader header;
        header.book_flags = snapshot_.book_flags;
        header.seq = last_seq_;
        header.n_bids = static_cast<std::uint32_t>(snapshot_.bids.size());
        header.n_asks = static_cast<std::uint32_t>(snapshot_.asks.size());
        const std::size_t level_bytes = sizeof(WireLevel);
        out_.resize(sizeof(header) + (snapshot_.bids.size() + snapshot_.asks.size()) * level_bytes);
        store(out_, header);
        std::byte* p = out_.data() + sizeof(header);
        std::memcpy(p, snapshot_.bids.data(), snapshot_.bids.size() * level_bytes);
        std::memcpy(p + snapshot_.bids.size() * level_bytes, snapshot_.asks.data(),
                    snapshot_.asks.size() * level_bytes);
        net::send_all(clients_[k], out_);
        serve_ns_.push_back(now_ns() - t0);
      }
    } catch (const std::exception& e) {
      std::cerr << "snapshot_server: client error: " << e.what() << "\n";
      ok = false;
    }
    if (!ok) clients_.erase(clients_.begin() + static_cast<std::ptrdiff_t>(k));
  }

  std::string ip_;
  net::Socket ingest_listener_;
  net::Socket client_listener_;
  net::Socket ingest_;
  std::vector<net::Socket> clients_;
  OrderBook book_;
  Seq last_seq_ = 0;
  std::vector<std::byte> in_;  // bytes received from the publisher, possibly a partial packet
  std::size_t have_ = 0;
  BookSnapshot snapshot_;
  std::vector<std::byte> out_;
  std::uint64_t messages_ = 0;
  std::uint64_t sequence_errors_ = 0;
  std::uint64_t sessions_ = 0;
  std::vector<std::uint64_t> serve_ns_;
};

}  // namespace
}  // namespace mdfeed

int main(int argc, char** argv) {
  try {
    const mdfeed::cli::Args args(argc, argv);
    mdfeed::net::ignore_sigpipe();
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    mdfeed::Server server(args);
    std::cerr << "snapshot_server: ready\n";
    server.run();
    mdfeed::cli::emit(args, server.summary());
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "snapshot_server: " << e.what() << "\n";
    return 1;
  }
}
