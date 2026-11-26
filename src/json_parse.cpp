// yjs/src/structs/Content{JSON,Embed,Format}.js: they read the wire text with JSON.parse.
#include "ycpp/json.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <string>
#include <string_view>
#include <utility>

#include "ycpp/encoding.hpp"

namespace ycpp {

namespace {

constexpr std::string_view whitespace = " \t\n\r";

bool is_digit(char letter) { return letter >= '0' && letter <= '9'; }

void append_utf8(std::pmr::string& text, std::uint32_t code_point) {
  if (code_point < 0x80) {
    text.push_back(static_cast<char>(code_point));
  } else if (code_point < 0x800) {
    text.push_back(static_cast<char>(0xc0 | (code_point >> 6)));
    text.push_back(static_cast<char>(0x80 | (code_point & 0x3f)));
  } else if (code_point < 0x10000) {
    text.push_back(static_cast<char>(0xe0 | (code_point >> 12)));
    text.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3f)));
    text.push_back(static_cast<char>(0x80 | (code_point & 0x3f)));
  } else {
    text.push_back(static_cast<char>(0xf0 | (code_point >> 18)));
    text.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3f)));
    text.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3f)));
    text.push_back(static_cast<char>(0x80 | (code_point & 0x3f)));
  }
}

struct Parser {
  std::string_view text;
  std::size_t position = 0;
  std::pmr::memory_resource* memory;
  std::size_t depth = 0;

  bool done() const { return position >= text.size(); }
  char peek() const { return text[position]; }

  void skip_whitespace() {
    while (!done() && whitespace.find(text[position]) != std::string_view::npos) {
      ++position;
    }
  }

  bool consume(std::string_view word) {
    if (text.compare(position, word.size(), word) != 0) {
      return false;
    }
    position += word.size();
    return true;
  }

  std::expected<Any, Error> parse_value() {
    skip_whitespace();
    if (done()) {
      return std::unexpected(Error::malformed);
    }
    switch (peek()) {
      case '{':
        return parse_object();
      case '[':
        return parse_array();
      case '"': {
        auto value = parse_string();
        if (!value) {
          return std::unexpected(value.error());
        }
        return Any{std::move(*value)};
      }
      case 't':
        return consume("true") ? std::expected<Any, Error>(Any{true})
                               : std::unexpected(Error::malformed);
      case 'f':
        return consume("false") ? std::expected<Any, Error>(Any{false})
                                : std::unexpected(Error::malformed);
      case 'n':
        return consume("null") ? std::expected<Any, Error>(Any{nullptr})
                               : std::unexpected(Error::malformed);
      default:
        return parse_number();
    }
  }

  std::expected<Any, Error> parse_object() {
    if (++depth > max_any_depth) {
      return std::unexpected(Error::malformed);
    }
    ++position;
    AnyMap map{std::pmr::vector<std::pair<std::pmr::string, Any>>(memory)};
    skip_whitespace();
    if (!done() && peek() == '}') {
      --depth;
      ++position;
      return Any{std::move(map)};
    }
    while (true) {
      skip_whitespace();
      if (done() || peek() != '"') {
        return std::unexpected(Error::malformed);
      }
      auto key = parse_string();
      if (!key) {
        return std::unexpected(key.error());
      }
      skip_whitespace();
      if (done() || peek() != ':') {
        return std::unexpected(Error::malformed);
      }
      ++position;
      auto value = parse_value();
      if (!value) {
        return std::unexpected(value.error());
      }
      map.entries.emplace_back(std::move(*key), std::move(*value));
      skip_whitespace();
      if (done()) {
        return std::unexpected(Error::malformed);
      }
      if (peek() == ',') {
        ++position;
        continue;
      }
      if (peek() != '}') {
        return std::unexpected(Error::malformed);
      }
      --depth;
      ++position;
      dedupe_keys(map, memory);
      return Any{std::move(map)};
    }
  }

  // JSON.parse keeps the first position of a duplicated key and its last value, so every pair is
  // appended and one sort restores both: sorting by key finds the runs, sorting by position puts
  // the survivors back in first-appearance order.
  static void dedupe_keys(AnyMap& map, std::pmr::memory_resource* memory) {
    using Entry = std::pair<std::pmr::string, Any>;
    std::pmr::vector<Entry>& entries = map.entries;
    if (entries.size() < 2) {
      return;
    }
    std::pmr::vector<std::size_t> order(memory);
    order.resize(entries.size());
    for (std::size_t index = 0; index < order.size(); ++index) {
      order[index] = index;
    }
    std::sort(order.begin(), order.end(), [&entries](std::size_t lhs, std::size_t rhs) {
      const int compared = entries[lhs].first.compare(entries[rhs].first);
      return compared < 0 || (compared == 0 && lhs < rhs);
    });

    struct Survivor {
      std::size_t position = 0;
      Entry entry;
    };
    std::pmr::vector<Survivor> survivors(memory);
    for (std::size_t index = 0; index < order.size();) {
      std::size_t last = index;
      while (last + 1 < order.size() && entries[order[last + 1]].first == entries[order[index]].first) {
        ++last;
      }
      survivors.push_back(Survivor{order[index],
                                   Entry{std::move(entries[order[index]].first),
                                         std::move(entries[order[last]].second)}});
      index = last + 1;
    }
    std::sort(survivors.begin(), survivors.end(),
              [](const Survivor& lhs, const Survivor& rhs) { return lhs.position < rhs.position; });

    entries.clear();
    for (Survivor& survivor : survivors) {
      entries.push_back(std::move(survivor.entry));
    }
  }

  std::expected<Any, Error> parse_array() {
    if (++depth > max_any_depth) {
      return std::unexpected(Error::malformed);
    }
    ++position;
    AnyArray array{std::pmr::vector<Any>(memory)};
    skip_whitespace();
    if (!done() && peek() == ']') {
      --depth;
      ++position;
      return Any{std::move(array)};
    }
    while (true) {
      skip_whitespace();
      if (done()) {
        return std::unexpected(Error::malformed);
      }
      if (peek() == ']') {
        --depth;
        ++position;
        return Any{std::move(array)};
      }
      auto value = parse_value();
      if (!value) {
        return std::unexpected(value.error());
      }
      array.items.push_back(std::move(*value));
      skip_whitespace();
      if (done()) {
        return std::unexpected(Error::malformed);
      }
      if (peek() == ',') {
        ++position;
        continue;
      }
      if (peek() != ']') {
        return std::unexpected(Error::malformed);
      }
      --depth;
      ++position;
      return Any{std::move(array)};
    }
  }

  std::uint32_t parse_hex4() {
    if (text.size() - position < 4) {
      return 0xffffffffu;
    }
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
      const char letter = text[position++];
      std::uint32_t digit = 0;
      if (letter >= '0' && letter <= '9') {
        digit = static_cast<std::uint32_t>(letter - '0');
      } else if (letter >= 'a' && letter <= 'f') {
        digit = static_cast<std::uint32_t>(letter - 'a' + 10);
      } else if (letter >= 'A' && letter <= 'F') {
        digit = static_cast<std::uint32_t>(letter - 'A' + 10);
      } else {
        return 0xffffffffu;
      }
      value = (value << 4) | digit;
    }
    return value;
  }

  std::expected<std::pmr::string, Error> parse_string() {
    ++position;  // the opening quote
    std::pmr::string result(memory);
    while (true) {
      if (done()) {
        return std::unexpected(Error::malformed);
      }
      const auto letter = static_cast<unsigned char>(text[position++]);
      if (letter == '"') {
        return result;
      }
      if (letter < 0x20) {
        return std::unexpected(Error::malformed);
      }
      if (letter != '\\') {
        result.push_back(static_cast<char>(letter));
        continue;
      }
      if (done()) {
        return std::unexpected(Error::malformed);
      }
      switch (text[position++]) {
        case '"':
          result.push_back('"');
          break;
        case '\\':
          result.push_back('\\');
          break;
        case '/':
          result.push_back('/');
          break;
        case 'b':
          result.push_back('\b');
          break;
        case 'f':
          result.push_back('\f');
          break;
        case 'n':
          result.push_back('\n');
          break;
        case 'r':
          result.push_back('\r');
          break;
        case 't':
          result.push_back('\t');
          break;
        case 'u': {
          std::uint32_t code_point = parse_hex4();
          if (code_point == 0xffffffffu) {
            return std::unexpected(Error::malformed);
          }
          if (code_point >= 0xd800 && code_point <= 0xdbff) {
            // A high surrogate needs its low half; a lone one has no UTF-8 form.
            // simplify: JSON.parse keeps lone surrogates, UTF-8 cannot carry them.
            if (text.compare(position, 2, "\\u") != 0) {
              return std::unexpected(Error::malformed);
            }
            position += 2;
            const std::uint32_t low = parse_hex4();
            if (low < 0xdc00 || low > 0xdfff) {
              return std::unexpected(Error::malformed);
            }
            code_point = 0x10000 + ((code_point - 0xd800) << 10) + (low - 0xdc00);
          } else if (code_point >= 0xdc00 && code_point <= 0xdfff) {
            return std::unexpected(Error::malformed);
          }
          append_utf8(result, code_point);
          break;
        }
        default:
          return std::unexpected(Error::malformed);
      }
    }
  }

  std::expected<Any, Error> parse_number() {
    const std::size_t start = position;
    if (!done() && peek() == '-') {
      ++position;
    }
    if (done()) {
      return std::unexpected(Error::malformed);
    }
    if (peek() == '0') {
      ++position;
    } else if (peek() >= '1' && peek() <= '9') {
      while (!done() && is_digit(peek())) {
        ++position;
      }
    } else {
      return std::unexpected(Error::malformed);
    }
    bool integral = true;
    if (!done() && peek() == '.') {
      integral = false;
      ++position;
      if (done() || !is_digit(peek())) {
        return std::unexpected(Error::malformed);
      }
      while (!done() && is_digit(peek())) {
        ++position;
      }
    }
    if (!done() && (peek() == 'e' || peek() == 'E')) {
      integral = false;
      ++position;
      if (!done() && (peek() == '+' || peek() == '-')) {
        ++position;
      }
      if (done() || !is_digit(peek())) {
        return std::unexpected(Error::malformed);
      }
      while (!done() && is_digit(peek())) {
        ++position;
      }
    }
    const std::string_view token = text.substr(start, position - start);
    const char* const first = token.data();
    const char* const last = token.data() + token.size();
    if (integral) {
      std::int64_t integer = 0;
      const auto result = std::from_chars(first, last, integer);
      if (result.ec == std::errc{} && result.ptr == last) {
        return Any{integer};
      }
    }
    double real = 0.0;
    const auto result = std::from_chars(first, last, real);
    if (result.ec == std::errc::result_out_of_range) {
      return Any{first[0] == '-' ? -std::numeric_limits<double>::infinity()
                                 : std::numeric_limits<double>::infinity()};
    }
    if (result.ec != std::errc{} || result.ptr != last) {
      return std::unexpected(Error::malformed);
    }
    return Any{real};
  }
};

}

std::expected<Any, Error> parse_json(std::string_view text, std::pmr::memory_resource* memory) {
  Parser parser{text, 0, memory, 0};
  auto value = parser.parse_value();
  if (!value) {
    return value;
  }
  parser.skip_whitespace();
  if (!parser.done()) {
    return std::unexpected(Error::malformed);
  }
  return value;
}

}
