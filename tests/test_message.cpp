#include "mdfeed/message.hpp"

#include <gtest/gtest.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

#include "mdfeed/day_file.hpp"
#include "test_util.hpp"

namespace mdfeed {
namespace {

using test::make_update;

std::vector<BookUpdate> consecutive(Seq first, std::size_t n) {
  std::vector<BookUpdate> out;
  for (std::size_t i = 0; i < n; ++i) {
    out.push_back(make_update(first + i, i % 2 == 0 ? Side::Bid : Side::Ask,
                              779'000 + static_cast<Price>(i), static_cast<std::uint32_t>(i * 3),
                              i == n - 1 ? kFlagEndOfEvent : 0, 1'793'491'200'000'000));
  }
  return out;
}

TEST(Message, RecordLayoutIsFixed) {
  EXPECT_EQ(sizeof(BookUpdate), 32U);
  EXPECT_EQ(sizeof(PacketHeader), 16U);
  EXPECT_EQ(sizeof(FileHeader), 64U);
  EXPECT_EQ(kMaxUpdatesPerPacket, 45U);
  EXPECT_LE(sizeof(PacketHeader) + kMaxUpdatesPerPacket * sizeof(BookUpdate), kMaxPacketBytes);
}

TEST(Message, DecodesHandWrittenBytes) {
  // A packet with one update, written byte by byte the way it travels on the wire
  // (little-endian), independent of our encoder.
  const std::array<unsigned char, 48> raw = {
      0x4D, 0x44, 0x46, 0x31,                          // magic "MDF1"
      0x01, 0x00,                                      // count = 1
      0x00, 0x00,                                      // flags
      0x2A, 0, 0, 0, 0, 0, 0, 0,                       // first_seq = 42
      0x2A, 0, 0, 0, 0, 0, 0, 0,                       // seq = 42
      0x40, 0x42, 0x0F, 0, 0, 0, 0, 0,                 // ts_us = 1,000,000
      0x18, 0xE6, 0x0B, 0, 0, 0, 0, 0,                 // price = 779,800 ticks (77,980.0 USDT)
      0xE8, 0x03, 0, 0,                                // qty = 1000 lots (1 BTC)
      0x01,                                            // side = ask
      0x02,                                            // flags = end of event
      0x00, 0x00};                                     // reserved
  std::array<std::byte, 48> bytes{};
  for (std::size_t i = 0; i < raw.size(); ++i) bytes[i] = std::byte{raw[i]};

  const auto view = decode_packet(bytes);
  ASSERT_TRUE(view);
  EXPECT_EQ(view->header.count, 1U);
  EXPECT_EQ(view->header.first_seq, 42U);
  const BookUpdate u = view->update(0);
  EXPECT_EQ(u.seq, 42U);
  EXPECT_EQ(u.ts_us, 1'000'000);
  EXPECT_EQ(u.price, 779'800);
  EXPECT_EQ(u.qty, 1000U);
  EXPECT_EQ(u.side, Side::Ask);
  EXPECT_EQ(u.flags, kFlagEndOfEvent);
}

TEST(Message, EncodeDecodeRoundTrip) {
  const auto updates = consecutive(1000, kMaxUpdatesPerPacket);
  std::array<std::byte, kMaxPacketBytes> buf{};
  const std::size_t n = encode_packet(buf, 1000, 0, updates);
  ASSERT_EQ(n, 16 + 45 * 32U);

  const auto view = decode_packet(std::span(buf).first(n));
  ASSERT_TRUE(view);
  EXPECT_EQ(view->header.first_seq, 1000U);
  ASSERT_EQ(view->header.count, updates.size());
  for (std::size_t i = 0; i < updates.size(); ++i) {
    EXPECT_EQ(view->update(i), updates[i]);
  }
}

TEST(Message, HeartbeatHasNoUpdates) {
  std::array<std::byte, 64> buf{};
  const std::size_t n = encode_packet(buf, 77, kPacketEndOfSession, {});
  ASSERT_EQ(n, sizeof(PacketHeader));
  const auto view = decode_packet(std::span(buf).first(n));
  ASSERT_TRUE(view);
  EXPECT_EQ(view->header.count, 0U);
  EXPECT_EQ(view->header.first_seq, 77U);
  EXPECT_EQ(view->header.flags, kPacketEndOfSession);
}

TEST(Message, EncodeRefusesTooManyUpdatesOrTooSmallBuffer) {
  std::array<std::byte, 4096> big{};
  EXPECT_EQ(encode_packet(big, 1, 0, consecutive(1, kMaxUpdatesPerPacket + 1)), 0U);
  std::array<std::byte, 40> small{};
  EXPECT_EQ(encode_packet(small, 1, 0, consecutive(1, 1)), 0U);  // needs 48 bytes
}

class MalformedPacket : public ::testing::Test {
 protected:
  void SetUp() override {
    const auto updates = consecutive(5, 3);
    size_ = encode_packet(buf_, 5, 0, updates);
    ASSERT_GT(size_, 0U);
  }
  std::optional<PacketView> decode(std::size_t size) const {
    return decode_packet(std::span(buf_).first(size));
  }
  std::array<std::byte, kMaxPacketBytes> buf_{};
  std::size_t size_ = 0;
};

TEST_F(MalformedPacket, ValidPacketDecodes) { EXPECT_TRUE(decode(size_)); }

TEST_F(MalformedPacket, TooShortForAHeader) { EXPECT_FALSE(decode(10)); }

TEST_F(MalformedPacket, TruncatedPayload) { EXPECT_FALSE(decode(size_ - 1)); }

TEST_F(MalformedPacket, TrailingBytes) { EXPECT_FALSE(decode(size_ + 1)); }

TEST_F(MalformedPacket, WrongMagic) {
  buf_[0] = std::byte{0xFF};
  EXPECT_FALSE(decode(size_));
}

TEST_F(MalformedPacket, CountTooLarge) {
  auto header = load<PacketHeader>(buf_);
  header.count = 200;
  store(buf_, header);
  EXPECT_FALSE(decode(size_));
}

TEST_F(MalformedPacket, SeqNumbersNotConsecutive) {
  auto u = load<BookUpdate>(std::span(buf_).subspan(sizeof(PacketHeader) + sizeof(BookUpdate)));
  u.seq += 1;  // second update claims seq 7 instead of 6
  store(std::span(buf_).subspan(sizeof(PacketHeader) + sizeof(BookUpdate)), u);
  EXPECT_FALSE(decode(size_));
}

TEST_F(MalformedPacket, InvalidSide) {
  buf_[sizeof(PacketHeader) + offsetof(BookUpdate, side)] = std::byte{7};
  EXPECT_FALSE(decode(size_));
}

class DayFile : public ::testing::Test {
 protected:
  std::filesystem::path path_ =
      std::filesystem::temp_directory_path() /
      ("mdfeed_test_" + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()) +
       ".bin");
  void TearDown() override { std::filesystem::remove(path_); }
};

TEST_F(DayFile, WriteAndReadBackInChunks) {
  const auto updates = consecutive(1, 1000);
  write_day_file(path_.string(), updates, "BTCUSDT");
  DayFileReader reader(path_.string());
  EXPECT_EQ(reader.header().count, 1000U);
  EXPECT_EQ(std::string(reader.header().symbol.data()), "BTCUSDT");
  EXPECT_EQ(reader.header().tick_size_e9, 100'000'000);

  std::vector<BookUpdate> chunk(333);
  std::vector<BookUpdate> all;
  while (const std::size_t n = reader.read(chunk)) {
    all.insert(all.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(n));
  }
  EXPECT_EQ(all, updates);

  reader.rewind();
  EXPECT_EQ(reader.read(chunk), 333U);
  EXPECT_EQ(chunk[0], updates[0]);
}

TEST_F(DayFile, RejectsWrongMagic) {
  std::ofstream(path_, std::ios::binary) << std::string(64, 'x');
  EXPECT_THROW(DayFileReader{path_.string()}, std::runtime_error);
}

TEST_F(DayFile, RejectsTruncatedFile) {
  write_day_file(path_.string(), consecutive(1, 10));
  std::filesystem::resize_file(path_, std::filesystem::file_size(path_) - 5);
  EXPECT_THROW(DayFileReader{path_.string()}, std::runtime_error);
}

}  // namespace
}  // namespace mdfeed
