// Counts heap allocations in a program, to check that hot loops allocate nothing.
//
// Linking src/alloc_counter.cpp into a program replaces the global operator new with a version
// that increments a counter and then calls malloc. It is a separate object file (CMake target
// mdfeed_alloc_counter), so only the benchmark and the tests use it, never the library itself.
#pragma once

#include <cstdint>

namespace mdfeed {

// Number of calls to operator new (any form) since the program started.
std::uint64_t allocation_count() noexcept;

}  // namespace mdfeed
