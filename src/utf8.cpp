// lib0/encoding.js writes strings with TextEncoder; decoding checks them the way the WHATWG UTF-8
// decoder (TextDecoder) does, so an ill-formed byte never reaches a string raw.
#include "ycpp/utf8.hpp"

#include <cstring>
#include <optional>
#include <utility>

#if defined(YCPP_UTF8_SIMD)
#include <bit>
#include <xsimd/xsimd.hpp>
#endif

namespace ycpp::utf8 {

namespace {

constexpr std::uint32_t replacement = 0xfffd;

bool scalar_is_valid(std::string_view text) {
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

std::optional<std::uint32_t> scalar_utf16_length(std::string_view text) {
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

#if defined(YCPP_UTF8_SIMD)

// A block of bytes is classified once, then validated against the bytes that precede it: this lane
// must be a continuation exactly when a lead one, two or three lanes back says so. That is the whole
// structural rule of UTF-8 and it needs no state across blocks.
using Bytes = xsimd::batch<std::uint8_t>;
using Mask = xsimd::batch_bool<std::uint8_t>;
constexpr std::size_t lane_count = Bytes::size;
static_assert(lane_count >= 8);

constexpr std::uint64_t all_lanes =
    lane_count >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << lane_count) - 1;

Mask equal_to(Bytes bytes, unsigned value) {
  return xsimd::eq(bytes, Bytes{static_cast<std::uint8_t>(value)});
}

struct Classes {
  Mask ascii;
  Mask cont;
  Mask lead2;
  Mask lead3;
  Mask lead4;
  Mask invalid;
};

// `C0` and `C1` are excluded from lead2 on purpose: they are overlong and no continuation is expected
// after them, which is exactly what the structural check needs. `F5`..`FF` fail every predicate.
Classes classify(Bytes bytes) {
  Classes classes;
  classes.ascii = xsimd::lt(bytes, Bytes{0x80});
  classes.cont = equal_to(bytes & Bytes{0xc0}, 0x80);
  classes.lead2 = xsimd::ge(bytes, Bytes{0xc2}) & xsimd::le(bytes, Bytes{0xdf});
  classes.lead3 = equal_to(bytes & Bytes{0xf0}, 0xe0);
  classes.lead4 = xsimd::ge(bytes, Bytes{0xf0}) & xsimd::le(bytes, Bytes{0xf4});
  classes.invalid = ~(classes.ascii | classes.cont | classes.lead2 | classes.lead3 | classes.lead4);
  return classes;
}

// Validates lane_count bytes at `current` given the bytes before them. Returns false only when the
// block is ill-formed, and then the caller re-runs the scalar walk, which defines the exact result.
bool scan_block(Bytes bytes, const std::uint8_t* current, std::uint64_t& units, bool count) {
  const Classes here = classify(bytes);
  const Bytes one = Bytes::load_unaligned(current - 1);
  const Bytes two = Bytes::load_unaligned(current - 2);
  const Bytes three = Bytes::load_unaligned(current - 3);
  // Any byte that is neither ASCII nor a continuation must open a sequence: `C0`, `C1` and `F5`..`FF`
  // are included here and rejected by `invalid` below, which keeps this check to one comparison.
  const Mask opens = xsimd::ge(one, Bytes{0xc0});
  const Mask opens_long = xsimd::ge(two, Bytes{0xe0});
  const Mask opens_longest = equal_to(three & Bytes{0xf8}, 0xf0);
  const Mask expected = opens | opens_long | opens_longest;
  // The second byte decides overlongs (E0 80..9F), surrogates (ED A0..BF) and values above U+10FFFF
  // (F4 90..BF).
  const Bytes next = Bytes::load_unaligned(current + 1);
  const Mask bad_second =
      (here.lead3 & equal_to(bytes, 0xe0) & xsimd::lt(next, Bytes{0xa0})) |
      (here.lead3 & equal_to(bytes, 0xed) & xsimd::ge(next, Bytes{0xa0})) |
      (here.lead4 & equal_to(bytes, 0xf0) & xsimd::lt(next, Bytes{0x90})) |
      (here.lead4 & equal_to(bytes, 0xf4) & xsimd::ge(next, Bytes{0x90}));
  if (xsimd::any(here.invalid | bad_second | (expected ^ here.cont))) {
    return false;
  }
  if (count) {
    const std::uint64_t continuations = here.cont.mask() & all_lanes;
    units += std::popcount(all_lanes & ~continuations) + std::popcount(here.lead4.mask() & all_lanes);
  }
  return true;
}

// Vectorised pass over a prefix of `text`. The returned offset is a code-point boundary: the walk
// stops a couple of blocks early and hands the rest to the scalar code, which validates it again, so
// no corner case depends on where a sequence straddles the end.
std::optional<std::pair<std::uint32_t, std::size_t>> vector_prefix(std::string_view text) {
  const std::size_t size = text.size();
  const std::size_t minimum = 8 * lane_count;
  if (size < minimum) {
    return std::nullopt;
  }
  const auto* data = reinterpret_cast<const std::uint8_t*>(text.data());
  const std::size_t validated_limit = ((size - 4) / lane_count) * lane_count;
  // Count whole blocks only, and stop on a code-point boundary: the scalar walk that follows starts
  // there, so no sequence is counted twice nor split across the two passes.
  std::size_t cut = validated_limit - 2 * lane_count;
  while (cut > 0 && (data[cut] & 0xc0) == 0x80) {
    cut -= lane_count;
  }
  std::uint64_t units = 0;
  // The first block has no history: three zero bytes stand in for it, and a zero byte is ASCII, which
  // never asks for a continuation. That is exactly the rule at a string's start.
  std::uint8_t head[3 + lane_count + 1] = {};
  std::memcpy(head + 3, data, static_cast<std::size_t>(lane_count) + 1);
  if (!scan_block(Bytes::load_unaligned(head + 3), head + 3, units, lane_count <= cut)) {
    return std::nullopt;
  }
  for (std::size_t offset = lane_count; offset + lane_count + 1 <= size && offset < validated_limit;
       offset += lane_count) {
    // ASCII runs are the common case and never need the structural check: an ASCII byte just before
    // the block proves no sequence straddles the boundary.
    const Bytes block = Bytes::load_unaligned(data + offset);
    if (data[offset - 1] < 0x80 && xsimd::all(xsimd::lt(block, Bytes{0x80}))) {
      if (offset + lane_count <= cut) {
        units += lane_count;
      }
      continue;
    }
    if (!scan_block(block, data + offset, units, offset + lane_count <= cut)) {
      return std::nullopt;
    }
  }
  return std::pair{static_cast<std::uint32_t>(units), cut};
}

#endif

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
#if defined(YCPP_UTF8_SIMD)
  if (const auto prefix = vector_prefix(text)) {
    return scalar_is_valid(text.substr(prefix->second));
  }
#endif
  return scalar_is_valid(text);
}

std::optional<std::uint32_t> utf16_length(std::string_view text) {
#if defined(YCPP_UTF8_SIMD)
  if (const auto prefix = vector_prefix(text)) {
    const auto tail = scalar_utf16_length(text.substr(prefix->second));
    if (!tail.has_value()) {
      return std::nullopt;
    }
    return prefix->first + *tail;
  }
#endif
  return scalar_utf16_length(text);
}

}
