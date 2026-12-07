// Binary formats: one L2 book update, the file of a whole day, UDP packets and snapshots.
//
// Everything is little-endian and has a fixed size, so a record can be copied straight
// from a file or a network buffer with std::memcpy.
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <type_traits>

namespace mdfeed {

static_assert(std::endian::native == std::endian::little,
              "the binary formats are little-endian; a big-endian host would need byte swaps");

using Price = std::int64_t;  // price in ticks (BTCUSDT: 1 tick = 0.1 USDT)
using Qty = std::int64_t;    // size in lots (BTCUSDT: 1 lot = 0.001 BTC)
using Seq = std::uint64_t;   // message sequence number, 1, 2, 3, ...

enum class Side : std::uint8_t { Bid = 0, Ask = 1 };

// Bits of BookUpdate::flags.
inline constexpr std::uint8_t kFlagSnapshot = 1U << 0;    // row of an exchange snapshot
inline constexpr std::uint8_t kFlagEndOfEvent = 1U << 1;  // last update with this exchange timestamp

// One L2 update: "the total size resting at `price` on `side` is now `qty`".
// qty == 0 means the price level is gone. This is the absolute size, not a change.
struct BookUpdate {
  Seq seq = 0;              // assigned by the publisher, no gaps at the source
  std::int64_t ts_us = 0;   // exchange timestamp, microseconds since 1970-01-01 UTC
  Price price = 0;          // ticks
  std::uint32_t qty = 0;    // lots (largest level of the day: 987,574 lots, far below 2^32)
  Side side = Side::Bid;
  std::uint8_t flags = 0;   // kFlagSnapshot | kFlagEndOfEvent
  std::uint16_t reserved = 0;

  friend bool operator==(const BookUpdate&, const BookUpdate&) = default;
};
static_assert(sizeof(BookUpdate) == 32, "two records per 64-byte cache line");
static_assert(std::is_trivially_copyable_v<BookUpdate>);
static_assert(offsetof(BookUpdate, price) == 16 && offsetof(BookUpdate, qty) == 24);

// ---------------------------------------------------------------------------------------------
// Day file: FileHeader followed by `count` BookUpdate records (written by tools/convert.py).
// ---------------------------------------------------------------------------------------------
inline constexpr std::array<char, 8> kFileMagic = {'M', 'D', 'F', 'B', 'O', 'O', 'K', '1'};

struct FileHeader {
  std::array<char, 8> magic = kFileMagic;
  std::uint32_t version = 1;
  std::uint32_t record_size = sizeof(BookUpdate);
  std::uint64_t count = 0;            // number of records after the header
  std::int64_t tick_size_e9 = 0;      // tick size in units of 1e-9 (0.1 -> 100'000'000)
  std::int64_t lot_size_e9 = 0;       // lot size in units of 1e-9 (0.001 -> 1'000'000)
  std::array<char, 24> symbol = {};   // zero-padded, e.g. "BTCUSDT"
};
static_assert(sizeof(FileHeader) == 64);
static_assert(std::is_trivially_copyable_v<FileHeader>);

// ---------------------------------------------------------------------------------------------
// UDP packet: PacketHeader followed by `count` BookUpdate records with consecutive seq numbers.
// count == 0 is a heartbeat: "the next message I send will have seq = first_seq".
// ---------------------------------------------------------------------------------------------
inline constexpr std::uint32_t kPacketMagic = 0x3146444DU;  // "MDF1" in memory
inline constexpr std::uint16_t kPacketEndOfSession = 1U << 0;

struct PacketHeader {
  std::uint32_t magic = kPacketMagic;
  std::uint16_t count = 0;  // number of updates in this packet
  std::uint16_t flags = 0;  // kPacketEndOfSession
  Seq first_seq = 0;        // seq of the first update (or of the next one, for a heartbeat)
};
static_assert(sizeof(PacketHeader) == 16);

// 1500-byte Ethernet MTU - 20 bytes IPv4 header - 8 bytes UDP header: no IP fragmentation.
inline constexpr std::size_t kMaxPacketBytes = 1472;
inline constexpr std::size_t kMaxUpdatesPerPacket =
    (kMaxPacketBytes - sizeof(PacketHeader)) / sizeof(BookUpdate);  // 45
static_assert(kMaxUpdatesPerPacket == 45);

// Writes header + updates into `out`. Returns the number of bytes written, or 0 if `out` is too
// small or there are too many updates. The updates must already carry consecutive seq numbers.
std::size_t encode_packet(std::span<std::byte> out, Seq first_seq, std::uint16_t flags,
                          std::span<const BookUpdate> updates) noexcept;

// A checked view of a received packet. The bytes stay in the caller's buffer.
struct PacketView {
  PacketHeader header;
  std::span<const std::byte> payload;  // header.count * sizeof(BookUpdate) bytes

  [[nodiscard]] BookUpdate update(std::size_t i) const noexcept {
    BookUpdate u;
    std::memcpy(&u, payload.data() + i * sizeof(BookUpdate), sizeof(BookUpdate));
    return u;
  }
};

// Validates magic, size, count, consecutive seq numbers and side values.
// Returns std::nullopt for anything malformed (a real handler must never trust the network).
std::optional<PacketView> decode_packet(std::span<const std::byte> in) noexcept;

// ---------------------------------------------------------------------------------------------
// Snapshot protocol over TCP. The client sends SnapshotRequest; the server answers with
// SnapshotHeader, then n_bids WireLevel (best bid first), then n_asks WireLevel (best ask first).
// ---------------------------------------------------------------------------------------------
inline constexpr std::uint32_t kSnapshotRequestMagic = 0x51524E53U;  // "SNRQ"
inline constexpr std::uint32_t kSnapshotMagic = 0x50414E53U;         // "SNAP"

struct SnapshotRequest {
  std::uint32_t magic = kSnapshotRequestMagic;
  std::uint32_t reserved = 0;
};
static_assert(sizeof(SnapshotRequest) == 8);

struct SnapshotHeader {
  std::uint32_t magic = kSnapshotMagic;
  std::uint32_t book_flags = 0;  // OrderBook::state_flags(): needed to continue exactly
  Seq seq = 0;                   // the book contains every update with seq <= this
  std::uint32_t n_bids = 0;
  std::uint32_t n_asks = 0;
  std::uint64_t reserved = 0;
};
static_assert(sizeof(SnapshotHeader) == 32);

struct WireLevel {
  Price price = 0;
  Qty qty = 0;
};
static_assert(sizeof(WireLevel) == 16);

// Copies a trivially copyable object to / from raw bytes (no reinterpret_cast, no aliasing UB).
template <class T>
void store(std::span<std::byte> out, const T& value) noexcept {
  static_assert(std::is_trivially_copyable_v<T>);
  std::memcpy(out.data(), &value, sizeof(T));
}

template <class T>
[[nodiscard]] T load(std::span<const std::byte> in) noexcept {
  static_assert(std::is_trivially_copyable_v<T>);
  T value;
  std::memcpy(&value, in.data(), sizeof(T));
  return value;
}

}  // namespace mdfeed
