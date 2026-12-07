// Checkpoints: (seq, book hash) pairs written by the handler and re-checked by replay_bench.
//
// The handler writes one after every recovery, every N messages and at the end. replay_bench
// rebuilds the book from the file without any network and compares the hash at the same seq.
#pragma once

#include <cstdint>
#include <cstdio>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "mdfeed/day_file.hpp"
#include "mdfeed/message.hpp"

namespace mdfeed {

enum CheckpointKind : std::uint32_t { kAfterRecovery = 1, kPeriodic = 2, kFinal = 3 };

struct Checkpoint {
  Seq seq = 0;
  std::uint64_t hash = 0;  // OrderBook::hash() after applying every message up to seq
  std::uint32_t kind = 0;
  std::uint32_t reserved = 0;
};
static_assert(sizeof(Checkpoint) == 24);

inline void write_checkpoints(const std::string& path, std::span<const Checkpoint> checkpoints) {
  const FilePtr f = open_file(path, "wb");
  if (!checkpoints.empty() && std::fwrite(checkpoints.data(), sizeof(Checkpoint),
                                          checkpoints.size(), f.get()) != checkpoints.size()) {
    throw std::runtime_error("cannot write " + path);
  }
}

inline std::vector<Checkpoint> read_checkpoints(const std::string& path) {
  const FilePtr f = open_file(path, "rb");
  std::vector<Checkpoint> out;
  Checkpoint c;
  while (std::fread(&c, sizeof(c), 1, f.get()) == 1) {
    out.push_back(c);
  }
  return out;
}

}  // namespace mdfeed
