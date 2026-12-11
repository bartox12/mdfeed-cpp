#include "mdfeed/net.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace mdfeed::net {

namespace {

[[noreturn]] void throw_errno(const std::string& what) {
  throw std::system_error(errno, std::generic_category(), what);
}

in_addr parse_ipv4(const std::string& ip) {
  in_addr addr{};
  if (::inet_pton(AF_INET, ip.c_str(), &addr) != 1) {
    throw std::invalid_argument("not an IPv4 address: " + ip);
  }
  return addr;
}

sockaddr_in make_address(const std::string& ip, std::uint16_t port) {
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_port = htons(port);  // network byte order (big-endian)
  sa.sin_addr = parse_ipv4(ip);
  return sa;
}

template <class T>
void set_option(const Socket& s, int level, int name, const T& value, const char* what) {
  if (::setsockopt(s.fd(), level, name, &value, sizeof(value)) != 0) {
    throw_errno(what);
  }
}

Socket new_socket(int type) {
  Socket s(::socket(AF_INET, type, 0));
  if (!s.valid()) {
    throw_errno("socket");
  }
  return s;
}

}  // namespace

void Socket::reset() noexcept {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

Socket udp_sender(const UdpChannel& channel, int ttl) {
  Socket s = new_socket(SOCK_DGRAM);
  set_option(s, SOL_SOCKET, SO_SNDBUF, 1 << 20, "SO_SNDBUF");
  if (channel.multicast) {
    // Without IP_MULTICAST_IF the kernel picks the interface of the default route (Wi-Fi on a
    // Mac); with Wi-Fi off send() then fails with "No route to host". Pin it to the loopback.
    const in_addr iface = parse_ipv4(channel.interface_ip);
    set_option(s, IPPROTO_IP, IP_MULTICAST_IF, iface, "IP_MULTICAST_IF");
    // BSD/macOS expect an unsigned char for these two options; Linux accepts it as well.
    const auto loop = static_cast<unsigned char>(1);
    set_option(s, IPPROTO_IP, IP_MULTICAST_LOOP, loop, "IP_MULTICAST_LOOP");
    const auto hops = static_cast<unsigned char>(ttl);
    set_option(s, IPPROTO_IP, IP_MULTICAST_TTL, hops, "IP_MULTICAST_TTL");
  }
  // "Connecting" a UDP socket only fixes the destination, so we can call send() without it.
  const sockaddr_in dest = make_address(channel.address, channel.port);
  if (::connect(s.fd(), reinterpret_cast<const sockaddr*>(&dest), sizeof(dest)) != 0) {
    throw_errno("connect (udp) to " + channel.address);
  }
  return s;
}

Socket udp_receiver(const UdpChannel& channel, int recv_buffer_bytes) {
  Socket s = new_socket(SOCK_DGRAM);
  set_option(s, SOL_SOCKET, SO_REUSEADDR, 1, "SO_REUSEADDR");
  set_option(s, SOL_SOCKET, SO_REUSEPORT, 1, "SO_REUSEPORT");  // several receivers per port
  // Ask for a big queue; Linux caps it at net.core.rmem_max, macOS at kern.ipc.maxsockbuf.
  // A failure here is not fatal: we report the size we actually got.
  ::setsockopt(s.fd(), SOL_SOCKET, SO_RCVBUF, &recv_buffer_bytes, sizeof(recv_buffer_bytes));

  // Multicast: bind to "any address" on the port and let the group membership pick packets.
  const std::string bind_ip = channel.multicast ? "0.0.0.0" : channel.address;
  const sockaddr_in local = make_address(bind_ip, channel.port);
  if (::bind(s.fd(), reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0) {
    throw_errno("bind udp port " + std::to_string(channel.port));
  }
  if (channel.multicast) {
    ip_mreq membership{};
    membership.imr_multiaddr = parse_ipv4(channel.address);
    membership.imr_interface = parse_ipv4(channel.interface_ip);  // join on the loopback
    set_option(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, membership, "IP_ADD_MEMBERSHIP");
  }
  return s;
}

Socket tcp_listen(const std::string& ip, std::uint16_t port, int backlog) {
  Socket s = new_socket(SOCK_STREAM);
  set_option(s, SOL_SOCKET, SO_REUSEADDR, 1, "SO_REUSEADDR");  // restart without waiting
  const sockaddr_in local = make_address(ip, port);
  if (::bind(s.fd(), reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0) {
    throw_errno("bind tcp port " + std::to_string(port));
  }
  if (::listen(s.fd(), backlog) != 0) {
    throw_errno("listen");
  }
  return s;
}

Socket tcp_accept(const Socket& listener) {
  Socket s(::accept(listener.fd(), nullptr, nullptr));
  if (!s.valid()) {
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
      return Socket{};
    }
    throw_errno("accept");
  }
  set_option(s, IPPROTO_TCP, TCP_NODELAY, 1, "TCP_NODELAY");
  return s;
}

Socket tcp_connect(const std::string& ip, std::uint16_t port) {
  Socket s = new_socket(SOCK_STREAM);
  const sockaddr_in remote = make_address(ip, port);
  if (::connect(s.fd(), reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)) != 0) {
    throw_errno("connect to " + ip + ":" + std::to_string(port));
  }
  // Send small messages immediately instead of waiting to batch them (Nagle's algorithm).
  set_option(s, IPPROTO_TCP, TCP_NODELAY, 1, "TCP_NODELAY");
  return s;
}

void set_nonblocking(const Socket& socket) {
  const int flags = ::fcntl(socket.fd(), F_GETFL, 0);
  if (flags < 0 || ::fcntl(socket.fd(), F_SETFL, flags | O_NONBLOCK) != 0) {
    throw_errno("fcntl O_NONBLOCK");
  }
}

void set_recv_timeout_ms(const Socket& socket, int milliseconds) {
  timeval tv{};
  tv.tv_sec = milliseconds / 1000;
  tv.tv_usec = (milliseconds % 1000) * 1000;
  set_option(socket, SOL_SOCKET, SO_RCVTIMEO, tv, "SO_RCVTIMEO");
}

int recv_buffer_size(const Socket& socket) {
  int size = 0;
  socklen_t len = sizeof(size);
  if (::getsockopt(socket.fd(), SOL_SOCKET, SO_RCVBUF, &size, &len) != 0) {
    throw_errno("getsockopt SO_RCVBUF");
  }
  return size;
}

std::uint64_t send_datagram(const Socket& socket, std::span<const std::byte> data) {
  std::uint64_t retries = 0;
  while (true) {
    const ssize_t n = ::send(socket.fd(), data.data(), data.size(), 0);
    if (n == static_cast<ssize_t>(data.size())) {
      return retries;
    }
    if (n >= 0) {
      throw std::runtime_error("datagram truncated");
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == ECONNREFUSED) {
      // Unicast only: an earlier datagram reached a port nobody listens on (ICMP "port
      // unreachable"), e.g. the handler has already stopped. For a UDP feed that is not an
      // error. Reporting it clears it, so this datagram is simply sent again.
      continue;
    }
    if (errno == ENOBUFS || errno == EAGAIN || errno == EWOULDBLOCK) {
      ++retries;  // the interface queue is full: give the receiver a moment
      std::this_thread::yield();
      continue;
    }
    throw_errno("send (udp)");
  }
}

void send_all(const Socket& socket, std::span<const std::byte> data) {
  std::size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t n = ::send(socket.fd(), data.data() + sent, data.size() - sent, 0);
    if (n > 0) {
      sent += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      pollfd p{socket.fd(), POLLOUT, 0};
      ::poll(&p, 1, 100);  // wait until the kernel has room again
      continue;
    }
    throw_errno("send (tcp)");
  }
}

bool recv_all(const Socket& socket, std::span<std::byte> data) {
  std::size_t got = 0;
  while (got < data.size()) {
    const ssize_t n = ::recv(socket.fd(), data.data() + got, data.size() - got, 0);
    if (n > 0) {
      got += static_cast<std::size_t>(n);
      continue;
    }
    if (n == 0) {
      return false;  // orderly shutdown by the peer
    }
    if (errno == EINTR) {
      continue;
    }
    throw_errno("recv (tcp)");  // includes EAGAIN after SO_RCVTIMEO expired
  }
  return true;
}

std::optional<std::size_t> try_recv(const Socket& socket, std::span<std::byte> buffer) {
  while (true) {
    const ssize_t n = ::recv(socket.fd(), buffer.data(), buffer.size(), MSG_DONTWAIT);
    if (n >= 0) {
      return static_cast<std::size_t>(n);
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return std::nullopt;
    }
    throw_errno("recv");
  }
}

bool wait_readable(const Socket& socket, int timeout_ms) {
  pollfd p{socket.fd(), POLLIN, 0};
  const int n = ::poll(&p, 1, timeout_ms);
  if (n < 0 && errno != EINTR) {
    throw_errno("poll");
  }
  return n > 0;
}

void ignore_sigpipe() noexcept { std::signal(SIGPIPE, SIG_IGN); }

}  // namespace mdfeed::net
