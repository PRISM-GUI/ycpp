// lib0/encoding.js writes strings with TextEncoder; decoding checks them the way the WHATWG UTF-8
// decoder (TextDecoder) does, so an ill-formed byte never reaches a string raw.
#include "ycpp/utf8.hpp"

#include <cstring>

namespace ycpp::utf8 {

namespace {

constexpr std::uint32_t replacement = 0xfffd;

}

Decoded next(std::string_view text, std::size_t index) {
  const auto lead = static_cast<unsigned char>(text[index]);
  if (lead < 0x80) {
    return Decoded{lead, 1, true};
  }

  std::size_t needed = 0;
  std::uint32_t code_point = 0;
  unsigned char lower = 0x80;
  unsigned char upper = 0xbf;
  if (lead >= 0xc2 && lead <= 0xdf) {
    needed = 1;
    code_point = lead & 0x1f;
  } else if (lead >= 0xe0 && lead <= 0xef) {
    needed = 2;
    code_point = lead & 0x0f;
    if (lead == 0xe0) {
      lower = 0xa0;
    }
    if (lead == 0xed) {
      upper = 0x9f;
    }
  } else if (lead >= 0xf0 && lead <= 0xf4) {
    needed = 3;
    code_point = lead & 0x07;
    if (lead == 0xf0) {
      lower = 0x90;
    }
    if (lead == 0xf4) {
      upper = 0x8f;
    }
  } else {
    return Decoded{replacement, 1, false};
  }

  std::size_t position = index + 1;
  for (std::size_t step = 0; step < needed; ++step) {
    if (position >= text.size()) {
      return Decoded{replacement, position - index, false};
    }
    const auto current = static_cast<unsigned char>(text[position]);
    if (current < lower || current > upper) {
      return Decoded{replacement, position - index, false};
    }
    lower = 0x80;
    upper = 0xbf;
    code_point = (code_point << 6) | (current & 0x3f);
    ++position;
  }
  return Decoded{code_point, position - index, true};
}

bool is_valid(std::string_view text) {
  std::size_t index = 0;
  while (index < text.size()) {
    // Keys, names and most payloads are ASCII, where a word at a time settles eight bytes at once.
    while (index + sizeof(std::uint64_t) <= text.size()) {
      std::uint64_t word = 0;
      std::memcpy(&word, text.data() + index, sizeof(word));
      if ((word & 0x8080808080808080ull) != 0) {
        break;
      }
      index += sizeof(word);
    }
    if (index == text.size()) {
      return true;
    }
    const Decoded decoded = next(text, index);
    if (!decoded.well_formed) {
      return false;
    }
    index += decoded.width;
  }
  return true;
}

std::optional<std::uint32_t> utf16_length(std::string_view text) {
  std::uint32_t units = 0;
  std::size_t index = 0;
  while (index < text.size()) {
    const Decoded decoded = next(text, index);
    if (!decoded.well_formed) {
      return std::nullopt;
    }
    units += decoded.code_point > 0xffff ? 2 : 1;
    index += decoded.width;
  }
  return units;
}

}
