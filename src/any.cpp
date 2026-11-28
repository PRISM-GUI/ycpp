// lib0/encoding.js writeAny and lib0/decoding.js readAny.
#include "ycpp/any.hpp"

#include "number_text.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <new>
#include <string>

#include "dragonbox/dragonbox_to_chars.h"
#include "ycpp/encoding.hpp"
#include "ycpp/utf8.hpp"

namespace ycpp {

namespace {

constexpr byte prefix_undefined = 127;
constexpr byte prefix_null = 126;
constexpr byte prefix_integer = 125;
constexpr byte prefix_float32 = 124;
constexpr byte prefix_float64 = 123;
constexpr byte prefix_big_int = 122;
constexpr byte prefix_false = 121;
constexpr byte prefix_true = 120;
constexpr byte prefix_string = 119;
constexpr byte prefix_object = 118;
constexpr byte prefix_array = 117;
constexpr byte prefix_binary = 116;
constexpr byte negative_zero = 0x40;
constexpr std::int64_t max_int31 = 2147483647;

// A JS object lists its array-index keys first, ascending, then the other keys in insertion order,
// and both Object.keys (which lib0 writes) and JSON.stringify follow that order.
bool array_index_key(std::string_view key) {
  if (key.empty() || key.size() > 10 || (key.size() > 1 && key.front() == '0')) {
    return false;
  }
  for (const char digit : key) {
    if (digit < '0' || digit > '9') {
      return false;
    }
  }
  return key.size() < 10 || key <= "4294967294";
}

// Canonical array-index keys compare numerically by length first, then digit by digit.
bool index_key_before(std::string_view left, std::string_view right) {
  return left.size() != right.size() ? left.size() < right.size() : left < right;
}

bool js_key_order(const AnyMap& map) {
  bool seen_other = false;
  std::string_view previous;
  for (const auto& entry : map.entries) {
    if (!array_index_key(entry.first)) {
      seen_other = true;
      continue;
    }
    if (seen_other || (!previous.empty() && !index_key_before(previous, entry.first))) {
      return false;
    }
    previous = entry.first;
  }
  return true;
}

std::pmr::vector<std::size_t> js_key_indices(const AnyMap& map) {
  std::pmr::vector<std::size_t> order(map.entries.get_allocator().resource());
  order.reserve(map.entries.size());
  for (std::size_t index = 0; index < map.entries.size(); ++index) {
    if (array_index_key(map.entries[index].first)) {
      order.push_back(index);
    }
  }
  // simplify: an object rarely has more than a handful of index keys, so the insertion sort keeps
  // the sort machinery out of the image; upgrade path is std::sort if a map with thousands of
  // numeric keys ever shows up.
  for (std::size_t index = 1; index < order.size(); ++index) {
    const std::size_t value = order[index];
    std::size_t write = index;
    while (write != 0 && index_key_before(map.entries[value].first,
                                          map.entries[order[write - 1]].first)) {
      order[write] = order[write - 1];
      --write;
    }
    order[write] = value;
  }
  for (std::size_t index = 0; index < map.entries.size(); ++index) {
    if (!array_index_key(map.entries[index].first)) {
      order.push_back(index);
    }
  }
  return order;
}

template <typename Emit>
void for_each_in_js_order(const AnyMap& map, Emit emit) {
  if (js_key_order(map)) {
    for (const auto& entry : map.entries) {
      emit(entry);
    }
    return;
  }
  for (const std::size_t index : js_key_indices(map)) {
    emit(map.entries[index]);
  }
}

bool is_integer_number(double value) {
  return std::isfinite(value) && std::trunc(value) == value;
}

bool fits_float32(double value) {
  if (std::isnan(value)) {
    return false;
  }
  if (std::isinf(value)) {
    return true;
  }
  if (std::fabs(value) > std::numeric_limits<float>::max()) {
    return false;
  }
  return static_cast<double>(static_cast<float>(value)) == value;
}

void write_number(Encoder& encoder, double value) {
  if (is_integer_number(value) && std::fabs(value) <= static_cast<double>(max_int31)) {
    encoder.write_uint8(prefix_integer);
    if (value == 0.0 && std::signbit(value)) {
      encoder.write_uint8(negative_zero);
    } else {
      encoder.write_var_int(static_cast<std::int64_t>(value));
    }
    return;
  }
  if (fits_float32(value)) {
    encoder.write_uint8(prefix_float32);
    encoder.write_float32(static_cast<float>(value));
    return;
  }
  encoder.write_uint8(prefix_float64);
  encoder.write_float64(value);
}

void append_hex(std::string& out, std::uint32_t value, std::size_t digits) {
  static constexpr char alphabet[] = "0123456789abcdef";
  for (std::size_t index = digits; index > 0; --index) {
    out += alphabet[(value >> ((index - 1) * 4)) & 0x0f];
  }
}

// std::to_string would pull newlib's stdio machinery into the image for a handful of digits.
void append_unsigned(std::string& out, std::uint64_t value) {
  std::array<char, 20> digits{};
  std::size_t count = 0;
  do {
    digits[count++] = static_cast<char>('0' + value % 10);
    value /= 10;
  } while (value != 0);
  while (count > 0) {
    --count;
    out += digits[count];
  }
}

void append_integer(std::string& out, std::int64_t value) {
  const bool negative = value < 0;
  if (negative) {
    out += '-';
  }
  // Negating in unsigned arithmetic keeps INT64_MIN representable.
  const std::uint64_t magnitude =
      negative ? 0 - static_cast<std::uint64_t>(value) : static_cast<std::uint64_t>(value);
  append_unsigned(out, magnitude);
}

std::string integer_text(std::int64_t value) {
  std::string result;
  append_integer(result, value);
  return result;
}

std::string quoted(std::string_view text) {
  std::string result = "\"";
  std::size_t index = 0;
  while (index < text.size()) {
    const utf8::Decoded decoded = utf8::next(text, index);
    switch (decoded.code_point) {
      case '"':
        result += "\\\"";
        break;
      case '\\':
        result += "\\\\";
        break;
      case '\b':
        result += "\\b";
        break;
      case '\f':
        result += "\\f";
        break;
      case '\n':
        result += "\\n";
        break;
      case '\r':
        result += "\\r";
        break;
      case '\t':
        result += "\\t";
        break;
      default:
        if (decoded.code_point < 0x20) {
          result += "\\u00";
          append_hex(result, decoded.code_point, 2);
        } else if (decoded.well_formed) {
          result.append(text.substr(index, decoded.width));
        } else {
          result += "\xef\xbf\xbd";
        }
    }
    index += decoded.width;
  }
  result += '"';
  return result;
}

int parse_exponent(std::string_view text) {
  int value = 0;
  std::size_t index = 0;
  bool negative = false;
  if (!text.empty() && (text.front() == '+' || text.front() == '-')) {
    negative = text.front() == '-';
    index = 1;
  }
  for (; index < text.size(); ++index) {
    value = value * 10 + (text[index] - '0');
  }
  return negative ? -value : value;
}

// ECMA-262 Number::toString, which is what JSON.stringify prints.
std::string ecmascript_number(std::string_view scientific) {
  std::string sign;
  if (!scientific.empty() && scientific.front() == '-') {
    sign = "-";
    scientific.remove_prefix(1);
  }
  const std::size_t exponent_at = scientific.find('e');
  const std::string_view significand = scientific.substr(0, exponent_at);
  const int exponent = parse_exponent(scientific.substr(exponent_at + 1));

  std::string digits;
  for (const char current : significand) {
    if (current != '.') {
      digits += current;
    }
  }
  const auto digits_count = static_cast<int>(digits.size());
  const int n = exponent + 1;

  std::string result = sign;
  if (n > 0 && n <= 21 && digits_count <= n) {
    result += digits;
    result.append(static_cast<std::size_t>(n - digits_count), '0');
  } else if (n > 0 && n <= 21) {
    result += digits.substr(0, static_cast<std::size_t>(n));
    result += '.';
    result += digits.substr(static_cast<std::size_t>(n));
  } else if (n > -6 && n <= 0) {
    result += "0.";
    result.append(static_cast<std::size_t>(-n), '0');
    result += digits;
  } else {
    result += digits.substr(0, 1);
    if (digits.size() > 1) {
      result += '.';
      result += digits.substr(1);
    }
    result += 'e';
    const int written_exponent = n - 1;
    result += written_exponent >= 0 ? '+' : '-';
    append_unsigned(result, static_cast<std::uint64_t>(written_exponent >= 0 ? written_exponent
                                                                            : -written_exponent));
  }
  return result;
}

std::string number_to_json(double value) {
  if (!std::isfinite(value)) {
    return "null";
  }
  if (value == 0.0) {
    return "0";
  }
  // Dragonbox rather than std::to_chars(double): libstdc++'s floating charconv costs ~200 KB of
  // text on a Cortex-M target. The shortest round-trip digits are the same either way.
  std::array<char, 32> buffer{};
  char* const end =
      jkj::dragonbox::to_chars(value, buffer.data(), jkj::dragonbox::policy::cache::compact);
  std::string scientific(buffer.data(), end);
  for (char& letter : scientific) {
    if (letter == 'E') {
      letter = 'e';
    }
  }
  return ecmascript_number(scientific);
}

std::string binary_to_json(std::span<const byte> bytes) {
  // JSON.stringify of a Uint8Array is an object keyed by index, not an array.
  std::string result = "{";
  bool first = true;
  for (std::size_t index = 0; index < bytes.size(); ++index) {
    if (!first) {
      result += ',';
    }
    first = false;
    result += '"';
    append_unsigned(result, index);
    result += "\":";
    append_unsigned(result, bytes[index]);
  }
  result += '}';
  return result;
}

std::string array_to_json(const AnyArray& array) {
  std::string result = "[";
  bool first = true;
  for (const Any& item : array.items) {
    if (!first) {
      result += ',';
    }
    first = false;
    result += to_json(item);
  }
  result += ']';
  return result;
}

std::string map_to_json(const AnyMap& map) {
  std::string result = "{";
  bool first = true;
  for_each_in_js_order(map, [&result, &first](const auto& entry) {
    if (entry.second.kind() == AnyKind::undefined) {
      return;
    }
    if (!first) {
      result += ',';
    }
    first = false;
    result += quoted(entry.first);
    result += ':';
    result += to_json(entry.second);
  });
  result += '}';
  return result;
}

}

std::string to_json_string(std::string_view text) {
  return quoted(text);
}

Any::Any(std::nullptr_t) : value_(nullptr) {}

Any::Any(bool value) : value_(value) {}

Any::Any(std::int64_t value) : value_(value) {}

Any::Any(double value) : value_(value) {}

Any::Any(BigInt value) : value_(value) {}

Any::Any(const char* value) : value_(std::pmr::string(value)) {}

Any::Any(std::string_view value) : value_(std::pmr::string(value)) {}

Any::Any(std::pmr::string value) : value_(std::move(value)) {}

Any::Any(Binary value) : value_(std::move(value)) {}

Any::Any(AnyArray value) : value_(std::move(value)) {}

Any::Any(AnyMap value) : value_(std::move(value)) {}

Any& Any::operator=(const Any& other) {
  if (this != &other) {
    this->~Any();
    ::new (static_cast<void*>(this)) Any(other);
  }
  return *this;
}

Any& Any::operator=(Any&& other) noexcept {
  if (this != &other) {
    this->~Any();
    ::new (static_cast<void*>(this)) Any(std::move(other));
  }
  return *this;
}

AnyKind Any::kind() const {
  static constexpr AnyKind kinds[] = {
      AnyKind::undefined, AnyKind::null,    AnyKind::boolean, AnyKind::integer, AnyKind::real,
      AnyKind::big_int,   AnyKind::string,  AnyKind::binary,  AnyKind::array,   AnyKind::map,
  };
  return kinds[value_.index()];
}

bool Any::as_bool() const {
  return std::get<bool>(value_);
}

std::int64_t Any::as_integer() const {
  return std::get<std::int64_t>(value_);
}

double Any::as_real() const {
  return std::get<double>(value_);
}

std::int64_t Any::as_big_int() const {
  return std::get<BigInt>(value_).value;
}

std::string_view Any::as_string() const {
  return std::get<std::pmr::string>(value_);
}

std::span<const byte> Any::as_binary() const {
  return std::get<Binary>(value_).bytes;
}

const AnyArray& Any::as_array() const {
  return std::get<AnyArray>(value_);
}

const AnyMap& Any::as_map() const {
  return std::get<AnyMap>(value_);
}

bool operator==(const Any& lhs, const Any& rhs) {
  return lhs.value_ == rhs.value_;
}

void Encoder::write_any(const Any& value) {
  switch (value.kind()) {
    case AnyKind::undefined:
      write_uint8(prefix_undefined);
      break;
    case AnyKind::null:
      write_uint8(prefix_null);
      break;
    case AnyKind::boolean:
      write_uint8(value.as_bool() ? prefix_true : prefix_false);
      break;
    case AnyKind::integer:
      write_number(*this, static_cast<double>(value.as_integer()));
      break;
    case AnyKind::real:
      write_number(*this, value.as_real());
      break;
    case AnyKind::big_int:
      write_uint8(prefix_big_int);
      write_big_int64(value.as_big_int());
      break;
    case AnyKind::string:
      write_uint8(prefix_string);
      write_var_string(value.as_string());
      break;
    case AnyKind::binary:
      write_uint8(prefix_binary);
      write_var_uint8_array(value.as_binary());
      break;
    case AnyKind::array: {
      const auto& items = value.as_array().items;
      write_uint8(prefix_array);
      write_var_uint(items.size());
      for (const Any& item : items) {
        write_any(item);
      }
      break;
    }
    case AnyKind::map: {
      const auto& map = value.as_map();
      write_uint8(prefix_object);
      write_var_uint(map.entries.size());
      for_each_in_js_order(map, [this](const auto& entry) {
        write_var_string(entry.first);
        write_any(entry.second);
      });
      break;
    }
  }
}

std::string to_json(const Any& value) {
  switch (value.kind()) {
    case AnyKind::undefined:
    case AnyKind::null:
      return "null";
    case AnyKind::boolean:
      return value.as_bool() ? "true" : "false";
    case AnyKind::integer:
      return integer_text(value.as_integer());
    case AnyKind::real:
      return number_to_json(value.as_real());
    case AnyKind::big_int:
      return integer_text(value.as_big_int());
    case AnyKind::string:
      return quoted(value.as_string());
    case AnyKind::binary:
      return binary_to_json(value.as_binary());
    case AnyKind::array:
      return array_to_json(value.as_array());
    case AnyKind::map:
      return map_to_json(value.as_map());
  }
  return "null";
}


namespace {

bool fits_depth(const Any& value, std::size_t depth, std::size_t limit) {
  if (depth > limit) {
    return false;
  }
  if (value.kind() == AnyKind::array) {
    for (const Any& item : value.as_array().items) {
      if (!fits_depth(item, depth + 1, limit)) {
        return false;
      }
    }
  } else if (value.kind() == AnyKind::map) {
    for (const auto& entry : value.as_map().entries) {
      if (!fits_depth(entry.second, depth + 1, limit)) {
        return false;
      }
    }
  }
  return true;
}

}

bool any_fits(const Any& value, std::size_t limit) { return fits_depth(value, 0, limit); }

namespace {

std::optional<Error> check_value(const Any& value, std::size_t depth, std::size_t limit) {
  if (depth > limit) {
    return Error::too_deep;
  }
  if (value.kind() == AnyKind::string) {
    return utf8::is_valid(value.as_string()) ? std::nullopt
                                             : std::optional<Error>{Error::malformed};
  }
  if (value.kind() == AnyKind::array) {
    for (const Any& item : value.as_array().items) {
      if (const auto problem = check_value(item, depth + 1, limit)) {
        return problem;
      }
    }
  } else if (value.kind() == AnyKind::map) {
    for (const auto& entry : value.as_map().entries) {
      if (!utf8::is_valid(entry.first)) {
        return Error::malformed;
      }
      if (const auto problem = check_value(entry.second, depth + 1, limit)) {
        return problem;
      }
    }
  }
  return std::nullopt;
}

}

std::optional<Error> any_writable(const Any& value, std::size_t limit) {
  return check_value(value, 0, limit);
}


std::string js_number_string(double value) {
  if (std::isnan(value)) return "NaN";
  if (std::isinf(value)) return value > 0 ? "Infinity" : "-Infinity";
  return number_to_json(value);
}

}
