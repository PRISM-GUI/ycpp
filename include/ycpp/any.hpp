// lib0 Any value: encoding.js writeAny, decoding.js readAny.
#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "ycpp/error.hpp"
#include <vector>

namespace ycpp {

using byte = std::uint8_t;

class Any;

struct BigInt {
  std::int64_t value;
};

struct Binary {
  std::pmr::vector<byte> bytes;
};

struct AnyArray {
  std::pmr::vector<Any> items;
};

struct AnyMap {
  std::pmr::vector<std::pair<std::pmr::string, Any>> entries;
};

enum class AnyKind {
  undefined,
  null,
  boolean,
  integer,
  real,
  big_int,
  string,
  binary,
  array,
  map,
};

class Any {
public:
  Any() = default;
  Any(const Any&) = default;
  Any(Any&&) = default;
  // Assigning by destroy-and-move-construct reuses the constructors the image already needs instead
  // of instantiating std::variant's copy and move assignment visitors.
  Any& operator=(const Any& other);
  Any& operator=(Any&& other) noexcept;
  Any(std::nullptr_t);
  Any(bool value);
  Any(std::int64_t value);
  Any(double value);
  Any(BigInt value);
  Any(const char* value);
  Any(std::string_view value);
  Any(std::pmr::string value);
  Any(Binary value);
  Any(AnyArray value);
  Any(AnyMap value);

  template <std::integral T>
    requires(!std::same_as<T, bool> && !std::same_as<T, std::int64_t>)
  Any(T value) : Any(static_cast<std::int64_t>(value)) {}

  AnyKind kind() const;
  bool as_bool() const;
  std::int64_t as_integer() const;
  double as_real() const;
  std::int64_t as_big_int() const;
  std::string_view as_string() const;
  std::span<const byte> as_binary() const;
  const AnyArray& as_array() const;
  const AnyMap& as_map() const;

  friend bool operator==(const Any& lhs, const Any& rhs);

private:
  std::variant<std::monostate, std::nullptr_t, bool, std::int64_t, double, BigInt,
               std::pmr::string, Binary, AnyArray, AnyMap>
      value_;
};

inline bool operator==(const BigInt& lhs, const BigInt& rhs) {
  return lhs.value == rhs.value;
}

inline bool operator==(const Binary& lhs, const Binary& rhs) {
  return lhs.bytes == rhs.bytes;
}

inline bool operator==(const AnyArray& lhs, const AnyArray& rhs) {
  return lhs.items == rhs.items;
}

inline bool operator==(const AnyMap& lhs, const AnyMap& rhs) {
  return lhs.entries == rhs.entries;
}

// undefined renders as null: JSON has no undefined.
std::string to_json(const Any& value);

// Whether a value is shallow enough to be written: lib0's reader refuses an Any nested deeper than
// max_any_depth, so a document must not create one. The walk stops at the limit.
bool any_fits(const Any& value, std::size_t limit);

// Why a value cannot be written locally, if it cannot: a peer (and a reload) would refuse it.
// `too_deep` for a value nested deeper than the decoder accepts, `malformed` for a string that is
// not valid UTF-8, which has no UTF-16 length and would corrupt a text's clocks.
std::optional<Error> any_writable(const Any& value, std::size_t limit);

// A JSON string literal, escaped as lib0's JSON output does.
std::string to_json_string(std::string_view text);

}
