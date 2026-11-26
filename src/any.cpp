// lib0/encoding.js writeAny and lib0/decoding.js readAny.
#include "ycpp/any.hpp"

#include <array>
#include <charconv>
#include <cmath>
#include <limits>
#include <string>

#include "ycpp/encoding.hpp"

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

std::string quoted(std::string_view text) {
  std::string result = "\"";
  for (const char current : text) {
    const auto code = static_cast<unsigned char>(current);
    switch (current) {
      case '"':
        result += "\\\"";
        break;
      case '\\':
        result += "\\\\";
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
        if (code < 0x20) {
          static constexpr char digits[] = "0123456789abcdef";
          result += "\\u00";
          result += digits[code >> 4];
          result += digits[code & 0x0f];
        } else {
          result += current;
        }
    }
  }
  result += '"';
  return result;
}

std::string number_to_json(double value) {
  if (!std::isfinite(value)) {
    return "null";
  }
  std::array<char, 32> buffer{};
  const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
  return std::string(buffer.data(), result.ptr);
}

std::string binary_to_json(std::span<const byte> bytes) {
  std::string result = "[";
  bool first = true;
  for (const byte value : bytes) {
    if (!first) {
      result += ',';
    }
    first = false;
    result += std::to_string(value);
  }
  result += ']';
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
  for (const auto& [key, item] : map.entries) {
    if (!first) {
      result += ',';
    }
    first = false;
    result += quoted(key);
    result += ':';
    result += to_json(item);
  }
  result += '}';
  return result;
}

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
      const auto& entries = value.as_map().entries;
      write_uint8(prefix_object);
      write_var_uint(entries.size());
      for (const auto& [key, item] : entries) {
        write_var_string(key);
        write_any(item);
      }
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
      return std::to_string(value.as_integer());
    case AnyKind::real:
      return number_to_json(value.as_real());
    case AnyKind::big_int:
      return std::to_string(value.as_big_int());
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

}
