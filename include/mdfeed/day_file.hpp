// Reading and writing the binary day file (FileHeader + fixed-size BookUpdate records).
#pragma once

#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>

#include "mdfeed/message.hpp"

namespace mdfeed {

// Closes a C FILE* when the unique_ptr that owns it goes away (RAII for C handles).
struct FileCloser {
  void operator()(std::FILE* f) const noexcept { std::fclose(f); }
};
using FilePtr = std::unique_ptr<std::FILE, FileCloser>;

// Opens a file or throws std::runtime_error with the reason.
FilePtr open_file(const std::string& path, const char* mode);

class DayFileReader {
 public:
  // Opens the file and checks the header (magic, version, record size, file length).
  explicit DayFileReader(const std::string& path);

  [[nodiscard]] const FileHeader& header() const noexcept { return header_; }
  [[nodiscard]] std::uint64_t remaining() const noexcept { return remaining_; }

  // Reads up to out.size() records into `out`. Returns how many; 0 at the end of the file.
  std::size_t read(std::span<BookUpdate> out);

  // Back to the first record.
  void rewind();

 private:
  FilePtr file_;
  FileHeader header_;
  std::uint64_t remaining_ = 0;
};

// Writes a complete day file (used by tests; the real file comes from tools/convert.py).
void write_day_file(const std::string& path, std::span<const BookUpdate> updates,
                    const std::string& symbol = "TEST", std::int64_t tick_size_e9 = 100'000'000,
                    std::int64_t lot_size_e9 = 1'000'000);

}  // namespace mdfeed
