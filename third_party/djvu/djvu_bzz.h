// MIT License — C++17 translation of matyushkin/djvu-rs (djvu-bzz)
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace djvu {

// Decompress a BZZ (ZP + MTF + BWT) stream into `out`.
// Returns true on success; on failure `out` is cleared and false is returned.
bool bzz_decode(const uint8_t* data, size_t size, std::vector<uint8_t>& out);

} // namespace djvu
