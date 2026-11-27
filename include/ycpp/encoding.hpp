// lib0/encoding.js (Encoder) and lib0/decoding.js (Decoder).
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory_resource>
#include <span>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/error.hpp"

namespace ycpp {

class Doc;

class Encoder {
public:
  explicit Encoder(std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  void write_var_uint(std::uint64_t value);
  void write_var_int(std::int64_t value);
  void write_var_string(std::string_view value);
  void write_var_uint8_array(std::span<const byte> value);
  void write_uint8(byte value);
  void write_float32(float value);
  void write_float64(double value);
  void write_big_int64(std::int64_t value);
  void write_any(const Any& value);

  std::span<const byte> bytes() const { return buffer_; }
  std::size_t size() const { return buffer_.size(); }
  std::pmr::memory_resource* memory() const { return buffer_.get_allocator().resource(); }

private:
  void write_big_endian(std::uint64_t value, std::size_t width);

  std::pmr::vector<byte> buffer_;
};

// Deeper Any nesting is refused: decoding recurses, and a board's stack is small.
// simplify: the recursion is capped instead of using an explicit stack, about 600 bytes of stack per
// nesting level on x86-64 (-O2). Upgrade path: an explicit heap stack in read_any, to_json,
// operator== and ~Any.
#ifndef YCPP_MAX_ANY_DEPTH
#define YCPP_MAX_ANY_DEPTH 32
#endif

inline constexpr std::size_t max_any_depth = YCPP_MAX_ANY_DEPTH;

class Decoder {
public:
  explicit Decoder(std::span<const byte> data,
                   std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  std::expected<std::uint64_t, Error> read_var_uint();
  std::expected<std::int64_t, Error> read_var_int();
  std::expected<std::pmr::string, Error> read_var_string();
  // The same string with its UTF-16 length: utf16_length validates and counts in one pass, so a text
  // struct is not walked twice (once to check, once to count) before it is copied into the content.
  struct CountedString {
    std::pmr::string text;
    std::uint32_t utf16_length = 0;
  };
  std::expected<CountedString, Error> read_var_string_counted();
  // The same bytes without the copy: a key is interned into the document's pool anyway, so only
  // the validation has to happen here.
  std::expected<std::string_view, Error> read_var_string_view();
  // The bytes without validation: only for a caller that already validated them (a stream update
  // validates the whole buffer in one read, then replays the text counts in the second).
  std::expected<std::string_view, Error> read_var_string_view_unchecked();
  std::expected<std::pmr::vector<byte>, Error> read_var_uint8_array();
  std::expected<byte, Error> read_uint8();
  std::expected<float, Error> read_float32();
  std::expected<double, Error> read_float64();
  std::expected<std::int64_t, Error> read_big_int64();
  std::expected<Any, Error> read_any();

  bool done() const { return position_ == data_.size(); }
  std::pmr::memory_resource* memory() const { return memory_; }

private:
  std::expected<std::span<const byte>, Error> take(std::uint64_t count);
  // No reserve() from a count read off the wire: a forged count would make a tiny update allocate a lot.
  std::expected<Any, Error> read_nested(std::expected<Any, Error> (Decoder::*read)());
  std::expected<Any, Error> read_array();
  std::expected<Any, Error> read_map();

  std::span<const byte> data_;
  std::size_t position_ = 0;
  std::size_t depth_ = 0;
  std::pmr::memory_resource* memory_;
};

}
