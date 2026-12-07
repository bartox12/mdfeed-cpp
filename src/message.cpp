#include "mdfeed/message.hpp"

namespace mdfeed {

std::size_t encode_packet(std::span<std::byte> out, Seq first_seq, std::uint16_t flags,
                          std::span<const BookUpdate> updates) noexcept {
  const std::size_t bytes = sizeof(PacketHeader) + updates.size() * sizeof(BookUpdate);
  if (updates.size() > kMaxUpdatesPerPacket || out.size() < bytes) {
    return 0;
  }
  PacketHeader header;
  header.count = static_cast<std::uint16_t>(updates.size());
  header.flags = flags;
  header.first_seq = first_seq;
  store(out, header);
  if (!updates.empty()) {  // memcpy with a null source pointer is UB even for 0 bytes
    std::memcpy(out.data() + sizeof(PacketHeader), updates.data(),
                updates.size() * sizeof(BookUpdate));
  }
  return bytes;
}

std::optional<PacketView> decode_packet(std::span<const std::byte> in) noexcept {
  if (in.size() < sizeof(PacketHeader)) {
    return std::nullopt;
  }
  const auto header = load<PacketHeader>(in);
  if (header.magic != kPacketMagic || header.count > kMaxUpdatesPerPacket ||
      in.size() != sizeof(PacketHeader) + header.count * sizeof(BookUpdate)) {
    return std::nullopt;
  }
  PacketView view{header, in.subspan(sizeof(PacketHeader))};
  for (std::size_t i = 0; i < header.count; ++i) {
    const BookUpdate u = view.update(i);
    if (u.seq != header.first_seq + i || (u.side != Side::Bid && u.side != Side::Ask)) {
      return std::nullopt;
    }
  }
  return view;
}

}  // namespace mdfeed
