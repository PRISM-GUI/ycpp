// lib0/encoding.js (Encoder) and lib0/decoding.js (Decoder).
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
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
  // lib0's -0: the sign bit is part of the encoding, and a run of zeros is written as -0.
  void write_var_int_parts(std::uint64_t magnitude, bool negative);
  void write_var_string(std::string_view value);
  void write_var_uint8_array(std::span<const byte> value);
  void write_uint8(byte value);
  void write_float32(float value);
  void write_float64(double value);
  void write_big_int64(std::int64_t value);
  void write_any(const Any& value);
  // Bytes with no length prefix: a v2 update appends its streams this way.
  void write_raw(std::span<const byte> value);

  std::span<const byte> bytes() const { return buffer_; }
  std::size_t size() const { return buffer_.size(); }
  void clear() { buffer_.clear(); }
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

// The largest value a var-uint on the wire may carry: lib0 refuses anything above the safe integer
// range, so a clock or a client id at 2^53 cannot be read back. A local counter saturates here.
inline constexpr std::uint64_t max_wire_uint = (std::uint64_t{1} << 53) - 1;

class Decoder {
public:
  Decoder() = default;
  explicit Decoder(std::span<const byte> data,
                   std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  std::expected<std::uint64_t, Error> read_var_uint();
  std::expected<std::int64_t, Error> read_var_int();
  // The magnitude and sign apart: lib0 encodes -0, which an int64 cannot carry.
  struct VarInt {
    std::uint64_t magnitude = 0;
    bool negative = false;
  };
  std::expected<VarInt, Error> read_var_int_parts();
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
  // The same range as a view: a v2 update's streams are decoded in place.
  std::expected<std::span<const byte>, Error> read_var_uint8_array_view();
  std::expected<byte, Error> read_uint8();
  std::expected<float, Error> read_float32();
  std::expected<double, Error> read_float64();
  std::expected<std::int64_t, Error> read_big_int64();
  std::expected<Any, Error> read_any();

  bool done() const { return position_ == data_.size(); }
  // What has not been read yet: a lib0 decoder hands its remainder to a nested one.
  std::span<const byte> rest() const { return data_.subspan(position_); }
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
  std::pmr::memory_resource* memory_ = std::pmr::new_delete_resource();
};

// lib0/encoding.js RleEncoder: equal uint8 values are written once, followed by a count.
class RleEncoder {
public:
  explicit RleEncoder(std::pmr::memory_resource* memory = std::pmr::new_delete_resource())
      : encoder_(memory) {}

  void write(byte value);
  // The encoder never flushes the last run: Yjs relies on a decoder repeating the last value.
  std::span<const byte> bytes() const { return encoder_.bytes(); }

private:
  Encoder encoder_;
  byte state_ = 0;
  std::uint32_t count_ = 0;
};

// lib0/encoding.js UintOptRleEncoder: a negative varint means "and a run count follows". lib0 writes
// -0 for a run of zeros, so the sign is written separately from the magnitude.
class UintOptRleEncoder {
public:
  explicit UintOptRleEncoder(std::pmr::memory_resource* memory = std::pmr::new_delete_resource())
      : encoder_(memory) {}

  void write(std::uint64_t value);
  std::span<const byte> bytes();

private:
  void flush();

  Encoder encoder_;
  std::uint64_t state_ = 0;
  std::uint32_t count_ = 0;
};

// lib0/encoding.js IntDiffOptRleEncoder: the difference to the last value, doubled, with the low bit
// carrying whether a run count follows.
class IntDiffOptRleEncoder {
public:
  explicit IntDiffOptRleEncoder(std::pmr::memory_resource* memory = std::pmr::new_delete_resource())
      : encoder_(memory) {}

  void write(std::int64_t value);
  std::span<const byte> bytes();

private:
  void flush();

  Encoder encoder_;
  std::int64_t state_ = 0;
  std::int64_t diff_ = 0;
  std::uint32_t count_ = 0;
};

// lib0/encoding.js StringEncoder: every string is concatenated into one table, and the lengths run
// through a UintOptRleEncoder.
class StringEncoder {
public:
  explicit StringEncoder(std::pmr::memory_resource* memory = std::pmr::new_delete_resource())
      : table_(memory), lengths_(memory) {}

  void write(std::string_view value);
  std::span<const byte> bytes();

private:
  std::pmr::string table_;
  UintOptRleEncoder lengths_;
  Encoder output_;
  bool flushed_ = false;
};

// lib0/decoding.js RleDecoder. Past the end of the stream the last value repeats forever: the
// encoder does not flush the count of its final run.
class RleDecoder {
public:
  explicit RleDecoder(std::span<const byte> data,
                      std::pmr::memory_resource* memory = std::pmr::new_delete_resource())
      : decoder_(data, memory) {}

  std::expected<byte, Error> read();

private:
  Decoder decoder_;
  byte state_ = 0;
  std::int64_t count_ = 0;
  bool started_ = false;
};

class UintOptRleDecoder {
public:
  explicit UintOptRleDecoder(std::span<const byte> data,
                             std::pmr::memory_resource* memory = std::pmr::new_delete_resource())
      : decoder_(data, memory) {}

  std::expected<std::uint64_t, Error> read();

private:
  Decoder decoder_;
  std::uint64_t state_ = 0;
  std::uint64_t count_ = 0;
};

class IntDiffOptRleDecoder {
public:
  explicit IntDiffOptRleDecoder(
      std::span<const byte> data,
      std::pmr::memory_resource* memory = std::pmr::new_delete_resource())
      : decoder_(data, memory) {}

  std::expected<std::int64_t, Error> read();

private:
  Decoder decoder_;
  // Wrapping arithmetic: the values lib0 carries are 32-bit clocks, but the shift below is on int64.
  std::uint64_t state_ = 0;
  std::int64_t diff_ = 0;
  std::uint64_t count_ = 0;
};

// lib0/decoding.js StringDecoder: a UTF-16 length names a slice of the concatenated UTF-8 table. A
// length that would split a surrogate pair cannot be represented in UTF-8 and is refused.
class StringDecoder {
public:
  explicit StringDecoder(std::span<const byte> data,
                         std::pmr::memory_resource* memory = std::pmr::new_delete_resource())
      : reader_(data, memory), memory_(memory) {}

  std::expected<std::string_view, Error> read_view();
  std::expected<std::pmr::string, Error> read();

private:
  std::expected<void, Error> start();

  Decoder reader_;
  std::pmr::memory_resource* memory_;
  std::span<const byte> table_;
  std::size_t position_ = 0;
  std::optional<UintOptRleDecoder> lengths_;
};

}
