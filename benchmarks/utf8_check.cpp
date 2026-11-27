// Differential check for the UTF-8 helpers: the same WHATWG decoder written as plain C++ below is the
// reference, and every input is compared against it. In a `-Dsimd=none` build this compares the
// portable code with itself; with `-Dsimd=sse4.2` (or avx2, native) it compares the xsimd kernels with
// the reference, over exhaustive short inputs, random bytes, random valid text and large strings.
//
// `utf8_check` exits 0 when every comparison agrees, 1 otherwise and prints the first divergence.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/utf8.hpp"

namespace {

// The reference: src/utf8.cpp before the xsimd kernels, verbatim.
constexpr std::uint32_t replacement = 0xfffd;

struct Decoded {
  std::uint32_t code_point;
  std::size_t width;
  bool well_formed;
};

Decoded reference_next(std::string_view text, std::size_t index) {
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

bool reference_is_valid(std::string_view text) {
  std::size_t index = 0;
  while (index < text.size()) {
    const Decoded decoded = reference_next(text, index);
    if (!decoded.well_formed) {
      return false;
    }
    index += decoded.width;
  }
  return true;
}

std::optional<std::uint32_t> reference_utf16_length(std::string_view text) {
  std::uint32_t units = 0;
  std::size_t index = 0;
  while (index < text.size()) {
    const Decoded decoded = reference_next(text, index);
    if (!decoded.well_formed) {
      return std::nullopt;
    }
    units += decoded.code_point > 0xffff ? 2 : 1;
    index += decoded.width;
  }
  return units;
}

std::string hex(std::string_view text) {
  std::string out;
  const std::size_t limit = text.size() < 64 ? text.size() : 64;
  for (std::size_t index = 0; index < limit; ++index) {
    char buffer[3];
    std::snprintf(buffer, sizeof(buffer), "%02x", static_cast<unsigned char>(text[index]));
    out += buffer;
  }
  if (text.size() > limit) {
    out += "...";
  }
  return out;
}

std::size_t failures = 0;
std::size_t checks = 0;

void compare(std::string_view text, const char* what) {
  ++checks;
  const bool expected_valid = reference_is_valid(text);
  const bool got_valid = ycpp::utf8::is_valid(text);
  const auto expected_units = reference_utf16_length(text);
  const auto got_units = ycpp::utf8::utf16_length(text);
  if (expected_valid == got_valid && expected_units == got_units) {
    return;
  }
  if (++failures <= 10) {
    std::printf("FAIL %s: %s\n  bytes %s\n  is_valid %d expected %d\n  units %s expected %s\n", what,
                text.size() > 64 ? "(first 64 bytes)" : "", hex(text).c_str(),
                static_cast<int>(got_valid), static_cast<int>(expected_valid),
                got_units.has_value() ? std::to_string(*got_units).c_str() : "nullopt",
                expected_units.has_value() ? std::to_string(*expected_units).c_str() : "nullopt");
  }
}

std::string append_code_point(std::string& out, std::uint32_t code_point) {
  if (code_point < 0x80) {
    out.push_back(static_cast<char>(code_point));
  } else if (code_point < 0x800) {
    out.push_back(static_cast<char>(0xc0 | (code_point >> 6)));
    out.push_back(static_cast<char>(0x80 | (code_point & 0x3f)));
  } else if (code_point < 0x10000) {
    out.push_back(static_cast<char>(0xe0 | (code_point >> 12)));
    out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3f)));
    out.push_back(static_cast<char>(0x80 | (code_point & 0x3f)));
  } else {
    out.push_back(static_cast<char>(0xf0 | (code_point >> 18)));
    out.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3f)));
    out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3f)));
    out.push_back(static_cast<char>(0x80 | (code_point & 0x3f)));
  }
  return out;
}

// Code points that are legal in UTF-8: no surrogates, nothing above U+10FFFF.
std::uint32_t random_code_point(std::mt19937_64& rng) {
  std::uint32_t code_point = 0;
  do {
    const std::uint32_t bucket = static_cast<std::uint32_t>(rng() % 5);
    const std::uint32_t span = bucket == 0 ? 0x80 : bucket == 1 ? 0x800 : bucket == 2 ? 0x10000 : 0x110000;
    code_point = static_cast<std::uint32_t>(rng() % span);
  } while ((code_point >= 0xd800 && code_point <= 0xdfff) || code_point > 0x10ffff);
  return code_point;
}

void exhaustive_short() {
  const std::vector<unsigned> bytes{0x00, 0x41, 0x7f, 0x80, 0x8f, 0x90, 0x9f, 0xa0,
                                    0xbf, 0xc0, 0xc1, 0xc2, 0xdf, 0xe0, 0xe1, 0xec,
                                    0xed, 0xee, 0xef, 0xf0, 0xf1, 0xf3, 0xf4, 0xf5,
                                    0xf8, 0xff};
  std::string text(3, '\0');
  for (const unsigned first : bytes) {
    text[0] = static_cast<char>(first);
    compare(std::string_view{text}.substr(0, 1), "one byte");
    for (const unsigned second : bytes) {
      text[1] = static_cast<char>(second);
      compare(std::string_view{text}.substr(0, 2), "two bytes");
      for (const unsigned third : bytes) {
        text[2] = static_cast<char>(third);
        compare(text, "three bytes");
      }
    }
  }
}

void exhaustive_leads() {
  const std::vector<unsigned> bytes{0x41, 0x80, 0xbf, 0xc2, 0xdf, 0xe0, 0xe1, 0xed,
                                    0xf0, 0xf1, 0xf4, 0xff};
  std::string text(4, '\0');
  for (const unsigned first : bytes) {
    text[0] = static_cast<char>(first);
    for (const unsigned second : bytes) {
      text[1] = static_cast<char>(second);
      for (const unsigned third : bytes) {
        text[2] = static_cast<char>(third);
        for (const unsigned fourth : bytes) {
          text[3] = static_cast<char>(fourth);
          compare(text, "four bytes");
        }
      }
    }
  }
}

void random_bytes() {
  std::mt19937_64 rng(20261127);
  for (int round = 0; round < 200000; ++round) {
    const std::size_t size = static_cast<std::size_t>(rng() % 65);
    std::string text(size, '\0');
    for (std::size_t index = 0; index < size; ++index) {
      // Mostly ASCII or continuation bytes, so the interesting boundaries come up often.
      const std::uint64_t pick = rng() % 4;
      text[index] = static_cast<char>(pick == 0 ? rng() % 0x80 : pick == 1 ? 0x80 + rng() % 0x40 : rng() % 256);
    }
    compare(text, "random bytes");
  }
}

// Above the vector path's minimum length, so the rejection path (a block that is ill-formed sends the
// whole string back to the scalar walk) is exercised too.
void random_long_bytes() {
  std::mt19937_64 rng(4242);
  for (int round = 0; round < 20000; ++round) {
    const std::size_t size = 120 + static_cast<std::size_t>(rng() % 2000);
    std::string text(size, '\0');
    for (std::size_t index = 0; index < size; ++index) {
      const std::uint64_t pick = rng() % 5;
      text[index] = static_cast<char>(pick == 0 ? 0x41 + rng() % 26
                                      : pick == 1 ? 0x80 + rng() % 0x40
                                      : pick == 2 ? 0xc2 + rng() % 0x1e
                                      : pick == 3 ? 0xe0 + rng() % 0x10
                                                 : 0xf0 + rng() % 0x05);
    }
    compare(text, "long random bytes");
    // One byte away from valid UTF-8 is the case a validator is most likely to get wrong.
    for (int fix = 0; fix < 3 && size > 0; ++fix) {
      text[static_cast<std::size_t>(rng() % size)] = static_cast<char>(0x80);
      compare(text, "long random bytes, mutated");
    }
  }
}

void random_valid() {
  std::mt19937_64 rng(7);
  for (int round = 0; round < 20000; ++round) {
    std::string text;
    const std::size_t target = static_cast<std::size_t>(rng() % 4096);
    while (text.size() < target) {
      append_code_point(text, random_code_point(rng));
    }
    compare(text, "random valid text");
  }
}

std::string mixed_block(std::size_t bytes) {
  const std::vector<std::string> pieces{"ascii ", "café ", "漢字 ", "😀 ", "naïve ", "тест "};
  std::string out;
  std::size_t index = 0;
  while (out.size() < bytes) {
    out += pieces[index++ % pieces.size()];
  }
  return out;
}

void large_strings() {
  std::mt19937_64 rng(11);
  std::string mixed = mixed_block(1u << 20);
  compare(mixed, "1 MB mixed text");
  // Every truncation of a sequence boundary.
  for (std::size_t size = 0; size < 400; ++size) {
    compare(std::string_view{mixed}.substr(0, size), "truncated mixed text");
  }
  // One byte changed: the six pieces sit at known offsets, so this hits every lead kind.
  for (int round = 0; round < 1000; ++round) {
    std::string mutated = mixed;
    const std::size_t position = static_cast<std::size_t>(rng() % mutated.size());
    mutated[position] = static_cast<char>(rng() % 256);
    const std::size_t before = failures;
    compare(mutated, "mutated mixed text");
    if (failures != before) {
      std::printf("  round %d, byte %zu of %zu becomes %02x, neighbours %02x %02x %02x %02x\n", round,
                  position, mutated.size(), static_cast<unsigned char>(mutated[position]),
                  static_cast<unsigned char>(mutated[position > 2 ? position - 2 : 0]),
                  static_cast<unsigned char>(mutated[position > 1 ? position - 1 : 0]),
                  static_cast<unsigned char>(mutated[position + 1 < mutated.size() ? position + 1 : 0]),
                  static_cast<unsigned char>(mutated[position + 2 < mutated.size() ? position + 2 : 0]));
    }
  }
  std::string valid;
  while (valid.size() < (1u << 20)) {
    append_code_point(valid, random_code_point(rng));
  }
  compare(valid, "1 MB random valid text");
  std::string ascii(1u << 20, 'a');
  compare(ascii, "1 MB ascii");
}

}

int main() {
  exhaustive_short();
  std::printf("short inputs: %zu checks, %zu failures\n", checks, failures);
  exhaustive_leads();
  std::printf("four-byte inputs: %zu checks, %zu failures\n", checks, failures);
  random_bytes();
  std::printf("random bytes: %zu checks, %zu failures\n", checks, failures);
  random_long_bytes();
  std::printf("long random bytes: %zu checks, %zu failures\n", checks, failures);
  random_valid();
  std::printf("random valid text: %zu checks, %zu failures\n", checks, failures);
  large_strings();
  std::printf("large strings: %zu checks, %zu failures\n", checks, failures);
  std::printf("%s\n", failures == 0 ? "utf8_check: every input agrees with the reference"
                                    : "utf8_check: FAILED");
  return failures == 0 ? 0 : 1;
}
