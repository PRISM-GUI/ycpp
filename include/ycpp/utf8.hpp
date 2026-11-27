// lib0/encoding.js writes strings with TextEncoder; decoding checks them the way the WHATWG UTF-8
// decoder (TextDecoder) does, so an ill-formed byte never reaches a string raw.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace ycpp::utf8 {

struct Decoded {
  std::uint32_t code_point = 0;  // U+FFFD when the subpart is ill-formed
  std::size_t width = 1;         // bytes consumed, at least one
  bool well_formed = false;
};

// One code point starting at `index`, which must be below text.size().
Decoded next(std::string_view text, std::size_t index);

bool is_valid(std::string_view text);

// UTF-16 code units, the unit Yjs counts string lengths in; nothing when the bytes are ill-formed.
// Validating and counting is a single pass, so a caller that needs both asks only for this.
std::optional<std::uint32_t> utf16_length(std::string_view text);

}
