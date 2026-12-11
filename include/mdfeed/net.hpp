// Thin RAII wrappers over POSIX sockets: UDP multicast (or unicast) and TCP.
//
// Errors throw std::system_error with the errno text, so callers cannot silently ignore them.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace mdfeed::net {

// Owns one file descriptor and closes it in the destructor. Move-only: two objects must never
// close the same descriptor.
class Socket {
 public:
  Socket() noexcept = default;
  explicit Socket(int fd) noexcept : fd_(fd) {}
  ~Socket() { reset(); }

  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;
  Socket(Socket&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  Socket& operator=(Socket&& other) noexcept {
    if (this != &other) {
      reset();
      fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
  }

  [[nodiscard]] int fd() const noexcept { return fd_; }
  [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
  void reset() noexcept;

 private:
  int fd_ = -1;
};

// Where UDP packets go. `multicast` false means plain unicast to `address` (the fallback).
struct UdpChannel {
  std::string address = "239.255.0.1";  // multicast group (or unicast IP)
  std::uint16_t port = 30001;
  std::string interface_ip = "127.0.0.1";  // local interface: 127.0.0.1 is the loopback (lo0)
  bool multicast = true;
};

// A UDP socket that sends to `channel` with send(). For multicast it sets the outgoing interface
// (IP_MULTICAST_IF), keeps local delivery on (IP_MULTICAST_LOOP) and limits the TTL.
Socket udp_sender(const UdpChannel& channel, int ttl = 1);

// A UDP socket bound to channel.port; for multicast it joins the group on channel.interface_ip.
// recv_buffer_bytes asks the kernel for a larger receive queue (it may grant less).
Socket udp_receiver(const UdpChannel& channel, int recv_buffer_bytes);

Socket tcp_listen(const std::string& ip, std::uint16_t port, int backlog = 16);
Socket tcp_accept(const Socket& listener);  // invalid Socket if none is waiting (non-blocking)
Socket tcp_connect(const std::string& ip, std::uint16_t port);

void set_nonblocking(const Socket& socket);
void set_recv_timeout_ms(const Socket& socket, int milliseconds);
[[nodiscard]] int recv_buffer_size(const Socket& socket);

// Sends one datagram. If the kernel's send queue is full (ENOBUFS on macOS), waits briefly and
// retries; returns how many retries that took. "Nobody is listening" (ECONNREFUSED after an
// earlier unicast datagram) is not an error for a feed and is not counted.
std::uint64_t send_datagram(const Socket& socket, std::span<const std::byte> data);

// Sends all bytes, looping over partial writes. Works for blocking and non-blocking sockets.
void send_all(const Socket& socket, std::span<const std::byte> data);

// Reads exactly data.size() bytes. Returns false if the peer closed the connection first.
// Throws on errors, including a receive timeout.
[[nodiscard]] bool recv_all(const Socket& socket, std::span<std::byte> data);

// Non-blocking read: std::nullopt if nothing is available now, 0 if the TCP peer closed,
// otherwise the number of bytes (for UDP: the size of one datagram).
[[nodiscard]] std::optional<std::size_t> try_recv(const Socket& socket,
                                                  std::span<std::byte> buffer);

// Waits until the socket is readable or timeout_ms passes. Returns true if readable.
[[nodiscard]] bool wait_readable(const Socket& socket, int timeout_ms);

// Writing to a closed TCP connection raises SIGPIPE, which kills the process by default.
// Call once at program start so it becomes an ordinary EPIPE error instead.
void ignore_sigpipe() noexcept;

}  // namespace mdfeed::net
