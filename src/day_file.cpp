#include "mdfeed/day_file.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <stdexcept>

namespace mdfeed {

FilePtr open_file(const std::string& path, const char* mode) {
  FilePtr f(std::fopen(path.c_str(), mode));
  if (!f) {
    throw std::runtime_error("cannot open " + path + ": " + std::strerror(errno));
  }
  return f;
}

DayFileReader::DayFileReader(const std::string& path) : file_(open_file(path, "rb")) {
  if (std::fread(&header_, sizeof(header_), 1, file_.get()) != 1) {
    throw std::runtime_error(path + ": file too short for a header");
  }
  if (header_.magic != kFileMagic || header_.version != 1 ||
      header_.record_size != sizeof(BookUpdate)) {
    throw std::runtime_error(path + ": not an mdfeed day file (bad magic/version/record size)");
  }
  // The file length must match the record count exactly, otherwise it was cut off.
  std::fseek(file_.get(), 0, SEEK_END);
  const long size = std::ftell(file_.get());
  const auto expected = sizeof(FileHeader) + header_.count * sizeof(BookUpdate);
  if (size < 0 || static_cast<std::uint64_t>(size) != expected) {
    throw std::runtime_error(path + ": length does not match the record count in the header");
  }
  rewind();
}

std::size_t DayFileReader::read(std::span<BookUpdate> out) {
  const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), remaining_));
  if (want == 0) {
    return 0;
  }
  const std::size_t got = std::fread(out.data(), sizeof(BookUpdate), want, file_.get());
  if (got != want) {
    throw std::runtime_error("short read from day file");
  }
  remaining_ -= got;
  return got;
}

void DayFileReader::rewind() {
  std::fseek(file_.get(), static_cast<long>(sizeof(FileHeader)), SEEK_SET);
  remaining_ = header_.count;
}

void write_day_file(const std::string& path, std::span<const BookUpdate> updates,
                    const std::string& symbol, std::int64_t tick_size_e9,
                    std::int64_t lot_size_e9) {
  FileHeader header;
  header.count = updates.size();
  header.tick_size_e9 = tick_size_e9;
  header.lot_size_e9 = lot_size_e9;
  std::copy_n(symbol.begin(), std::min(symbol.size(), header.symbol.size() - 1),
              header.symbol.begin());
  const FilePtr f = open_file(path, "wb");
  if (std::fwrite(&header, sizeof(header), 1, f.get()) != 1 ||
      (!updates.empty() && std::fwrite(updates.data(), sizeof(BookUpdate), updates.size(),
                                       f.get()) != updates.size())) {
    throw std::runtime_error("cannot write " + path);
  }
}

}  // namespace mdfeed
