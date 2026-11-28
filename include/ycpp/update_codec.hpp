// yjs/src/utils/UpdateEncoder.js (DSEncoderV1/V2, UpdateEncoderV1/V2) and UpdateDecoder.js
// (DSDecoderV1/V2, UpdateDecoderV1/V2). One struct reader/writer in src/update_shared.hpp is
// instantiated with these, so v1 and v2 share their struct and delete-set code.
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/content.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/error.hpp"
#include "ycpp/id.hpp"
#include "ycpp/json.hpp"
#include "ycpp/utf8.hpp"

namespace ycpp {

// Write side, v1: every field goes straight into the caller's encoder.
class UpdateEncoderV1 {
public:
  explicit UpdateEncoderV1(Encoder& rest) : rest_(rest) {}

  std::pmr::memory_resource* memory() const { return rest_.memory(); }

  void write_raw_var_uint(std::uint64_t value) { rest_.write_var_uint(value); }
  void write_raw(std::span<const byte> value) { rest_.write_raw(value); }
  void write_client(std::uint64_t client) { write_raw_var_uint(client); }
  void write_info(std::uint8_t info) { rest_.write_uint8(info); }
  void write_len(std::uint64_t len) { write_raw_var_uint(len); }
  void write_key(std::string_view key) { rest_.write_var_string(key); }
  void write_string(std::string_view value) { rest_.write_var_string(value); }
  void write_parent_info(bool is_key) { write_raw_var_uint(is_key ? 1 : 0); }
  void write_type_ref(std::uint32_t type_ref) { write_raw_var_uint(type_ref); }
  void write_any(const Any& value) { rest_.write_any(value); }
  void write_buf(std::span<const byte> value) { rest_.write_var_uint8_array(value); }
  void write_json(const Any& value) { rest_.write_var_string(to_json(value)); }
  void write_left_id(ID id) { write_id(id); }
  void write_right_id(ID id) { write_id(id); }
  void reset_ds_cur_val() {}
  void write_ds_clock(std::uint32_t clock) { rest_.write_var_uint(clock); }
  void write_ds_len(std::uint32_t len) { rest_.write_var_uint(len); }

  // The v1 update is the rest encoder itself; a lazy writer takes it and starts a fresh fragment.
  std::pmr::vector<byte> take_rest() {
    std::pmr::vector<byte> bytes(rest_.bytes().begin(), rest_.bytes().end(), memory());
    rest_.clear();
    return bytes;
  }

  std::vector<byte> finish() { return {rest_.bytes().begin(), rest_.bytes().end()}; }

private:
  void write_id(ID id) {
    rest_.write_var_uint(id.client);
    rest_.write_var_uint(id.clock);
  }

  Encoder& rest_;
};

// Write side, v2: the clock, key, info, type and length columns are buffered into their own
// run-length encoders, and appended to the output as length-prefixed streams.
class UpdateEncoderV2 {
public:
  explicit UpdateEncoderV2(std::pmr::memory_resource* memory = std::pmr::new_delete_resource())
      : rest_(memory), key_clock_(memory), client_(memory), left_clock_(memory),
        right_clock_(memory), info_(memory), strings_(memory), parent_info_(memory),
        type_ref_(memory), len_(memory) {}

  std::pmr::memory_resource* memory() const { return rest_.memory(); }

  void write_raw_var_uint(std::uint64_t value) { rest_.write_var_uint(value); }
  void write_raw(std::span<const byte> value) { rest_.write_raw(value); }
  void write_client(std::uint64_t client) { client_.write(client); }
  void write_info(std::uint8_t info) { info_.write(info); }
  void write_len(std::uint64_t len) { len_.write(len); }
  // keyMap is never filled in Yjs (its writeKey comment keeps the feature off), so every key is new.
  void write_key(std::string_view key) {
    key_clock_.write(next_key_clock_++);
    strings_.write(key);
  }
  void write_string(std::string_view value) { strings_.write(value); }
  void write_parent_info(bool is_key) { parent_info_.write(is_key ? 1 : 0); }
  void write_type_ref(std::uint32_t type_ref) { type_ref_.write(type_ref); }
  void write_any(const Any& value) { rest_.write_any(value); }
  void write_buf(std::span<const byte> value) { rest_.write_var_uint8_array(value); }
  void write_json(const Any& value) { rest_.write_any(value); }
  void write_left_id(ID id) {
    client_.write(id.client);
    left_clock_.write(id.clock);
  }
  void write_right_id(ID id) {
    client_.write(id.client);
    right_clock_.write(id.clock);
  }
  void reset_ds_cur_val() { ds_cur_val_ = 0; }
  void write_ds_clock(std::uint32_t clock) {
    rest_.write_var_uint(static_cast<std::uint64_t>(clock) - ds_cur_val_);
    ds_cur_val_ = clock;
  }
  void write_ds_len(std::uint32_t len) {
    rest_.write_var_uint(static_cast<std::uint64_t>(len) - 1);
    ds_cur_val_ += len;
  }

  std::pmr::vector<byte> take_rest() {
    std::pmr::vector<byte> bytes(rest_.bytes().begin(), rest_.bytes().end(), memory());
    rest_.clear();
    return bytes;
  }

  // toUint8Array: a feature flag, the nine streams, then the rest appended without a length.
  std::vector<byte> finish() {
    Encoder output;
    output.write_var_uint(0);
    output.write_var_uint8_array(key_clock_.bytes());
    output.write_var_uint8_array(client_.bytes());
    output.write_var_uint8_array(left_clock_.bytes());
    output.write_var_uint8_array(right_clock_.bytes());
    output.write_var_uint8_array(info_.bytes());
    output.write_var_uint8_array(strings_.bytes());
    output.write_var_uint8_array(parent_info_.bytes());
    output.write_var_uint8_array(type_ref_.bytes());
    output.write_var_uint8_array(len_.bytes());
    output.write_raw(rest_.bytes());
    return {output.bytes().begin(), output.bytes().end()};
  }

private:
  Encoder rest_;
  std::uint64_t next_key_clock_ = 0;
  IntDiffOptRleEncoder key_clock_;
  UintOptRleEncoder client_;
  IntDiffOptRleEncoder left_clock_;
  IntDiffOptRleEncoder right_clock_;
  RleEncoder info_;
  StringEncoder strings_;
  RleEncoder parent_info_;
  UintOptRleEncoder type_ref_;
  UintOptRleEncoder len_;
  std::uint64_t ds_cur_val_ = 0;
};

// Read side, v1.
class UpdateDecoderV1 {
public:
  UpdateDecoderV1(std::span<const byte> data,
                  std::pmr::memory_resource* memory = std::pmr::new_delete_resource())
      : rest_(data, memory) {}

  std::pmr::memory_resource* memory() const { return rest_.memory(); }

  std::expected<std::uint64_t, Error> read_raw_var_uint() { return rest_.read_var_uint(); }
  std::expected<std::uint64_t, Error> read_client() { return rest_.read_var_uint(); }
  std::expected<std::uint8_t, Error> read_info() { return rest_.read_uint8(); }
  std::expected<std::uint64_t, Error> read_len() { return rest_.read_var_uint(); }
  std::expected<std::uint32_t, Error> read_type_ref() {
    return read_clock();
  }
  std::expected<bool, Error> read_parent_info() {
    return rest_.read_var_uint().transform([](std::uint64_t value) { return value == 1; });
  }
  std::expected<std::pmr::string, Error> read_string() { return rest_.read_var_string(); }
  std::expected<std::string_view, Error> read_string_view() {
    return rest_.read_var_string_view();
  }
  std::expected<std::pmr::string, Error> read_key() { return read_string(); }
  std::expected<std::string_view, Error> read_string_view_unchecked() {
    return rest_.read_var_string_view_unchecked();
  }
  std::expected<Decoder::CountedString, Error> read_string_counted() {
    return rest_.read_var_string_counted();
  }
  std::expected<Any, Error> read_any() { return rest_.read_any(); }
  std::expected<Any, Error> read_json() {
    return rest_.read_var_string().and_then([this](std::pmr::string text) {
      return parse_json(text, memory());
    });
  }
  std::expected<std::pmr::vector<byte>, Error> read_buf() {
    return rest_.read_var_uint8_array();
  }
  std::expected<ID, Error> read_left_id() { return read_id(); }
  std::expected<ID, Error> read_right_id() { return read_id(); }
  void reset_ds_cur_val() {}
  std::expected<std::uint32_t, Error> read_ds_clock() { return read_ds_value(); }
  std::expected<std::uint32_t, Error> read_ds_len() { return read_ds_value(); }

private:
  // A delete-set clock or length is a 32-bit value; narrowing a larger wire value would turn a range
  // outside the addressable clocks into a small in-range one.
  std::expected<std::uint32_t, Error> read_ds_value() {
    const auto value = rest_.read_var_uint();
    if (!value) {
      return std::unexpected(value.error());
    }
    if (*value > 0xffffffffull) {
      return std::unexpected(Error::malformed);
    }
    return static_cast<std::uint32_t>(*value);
  }

  // Clocks are 32-bit on the wire: a larger value is a corrupt stream, not a clock.
  std::expected<std::uint32_t, Error> read_clock() {
    const auto value = rest_.read_var_uint();
    if (!value) {
      return std::unexpected(value.error());
    }
    if (*value > 0xffffffffull) {
      return std::unexpected(Error::malformed);
    }
    return static_cast<std::uint32_t>(*value);
  }

  std::expected<ID, Error> read_id() {
    const auto client = rest_.read_var_uint();
    if (!client) {
      return std::unexpected(client.error());
    }
    const auto clock = read_clock();
    if (!clock) {
      return std::unexpected(clock.error());
    }
    return ID{*client, *clock};
  }

  Decoder rest_;
};

// Read side, v2. The constructor has to read the stream table, so creation reports truncation.
class UpdateDecoderV2 {
public:
  static std::expected<UpdateDecoderV2, Error> create(
      std::span<const byte> data,
      std::pmr::memory_resource* memory = std::pmr::new_delete_resource()) {
    Decoder reader(data, memory);
    const auto flag = reader.read_var_uint();
    if (!flag) {
      return std::unexpected(Error::malformed);
    }
    std::array<std::span<const byte>, 9> parts{};
    for (std::span<const byte>& part : parts) {
      const auto stream = reader.read_var_uint8_array_view();
      if (!stream) {
        return std::unexpected(Error::malformed);
      }
      part = *stream;
    }
    return UpdateDecoderV2(std::move(reader), parts, memory);
  }

  std::pmr::memory_resource* memory() const { return rest_.memory(); }

  std::expected<std::uint64_t, Error> read_raw_var_uint() { return rest_.read_var_uint(); }
  std::expected<std::uint64_t, Error> read_client() { return client_.read(); }
  std::expected<std::uint8_t, Error> read_info() { return info_.read(); }
  std::expected<std::uint64_t, Error> read_len() { return len_.read(); }
  std::expected<std::uint32_t, Error> read_type_ref() {
    const auto value = type_ref_.read();
    if (!value) {
      return std::unexpected(value.error());
    }
    if (*value > 0xffffffffull) {
      return std::unexpected(Error::malformed);
    }
    return static_cast<std::uint32_t>(*value);
  }
  std::expected<bool, Error> read_parent_info() {
    return parent_info_.read().transform([](std::uint8_t value) { return value == 1; });
  }
  std::expected<std::pmr::string, Error> read_string() { return strings_.read(); }
  std::expected<std::string_view, Error> read_string_view() { return strings_.read_view(); }
  std::expected<std::string_view, Error> read_string_view_unchecked() {
    return strings_.read_view();
  }
  std::expected<std::pmr::string, Error> read_key() {
    const auto key = key_view();
    if (!key) {
      return std::unexpected(key.error());
    }
    return std::pmr::string(*key, memory_);
  }
  std::expected<Decoder::CountedString, Error> read_string_counted() {
    const auto text = strings_.read_view();
    if (!text) {
      return std::unexpected(text.error());
    }
    const std::optional<std::uint32_t> units = utf8::utf16_length(*text);
    if (!units.has_value()) {
      return std::unexpected(Error::malformed);
    }
    return Decoder::CountedString{std::pmr::string(*text, memory()), *units};
  }
  std::expected<Any, Error> read_any() { return rest_.read_any(); }
  std::expected<Any, Error> read_json() { return rest_.read_any(); }
  std::expected<std::pmr::vector<byte>, Error> read_buf() {
    return rest_.read_var_uint8_array();
  }
  std::expected<ID, Error> read_left_id() { return read_id_left(); }
  std::expected<ID, Error> read_right_id() { return read_id_right(); }
  void reset_ds_cur_val() { ds_cur_val_ = 0; }
  std::expected<std::uint32_t, Error> read_ds_clock() {
    const auto diff = rest_.read_var_uint();
    if (!diff) {
      return std::unexpected(diff.error());
    }
    if (ds_cur_val_ > max_clock_value - *diff) {
      return std::unexpected(Error::malformed);
    }
    ds_cur_val_ += *diff;
    return static_cast<std::uint32_t>(ds_cur_val_);
  }
  std::expected<std::uint32_t, Error> read_ds_len() {
    const auto value = rest_.read_var_uint();
    if (!value) {
      return std::unexpected(value.error());
    }
    if (*value >= max_clock_value) {
      return std::unexpected(Error::malformed);
    }
    const std::uint64_t len = *value + 1;
    if (ds_cur_val_ > max_clock_value - len) {
      return std::unexpected(Error::malformed);
    }
    ds_cur_val_ += len;
    return static_cast<std::uint32_t>(len);
  }

private:
  static constexpr std::uint64_t max_clock_value = 0xffffffffull;
  UpdateDecoderV2(Decoder rest, const std::array<std::span<const byte>, 9>& parts,
                  std::pmr::memory_resource* memory)
      : rest_(std::move(rest)), key_clock_(parts[0], memory), client_(parts[1], memory),
        left_clock_(parts[2], memory), right_clock_(parts[3], memory), info_(parts[4], memory),
        strings_(parts[5], memory), parent_info_(parts[6], memory),
        type_ref_(parts[7], memory), len_(parts[8], memory), memory_(memory),
        cached_keys_(memory) {}

  static std::expected<std::uint32_t, Error> clock_of(std::int64_t value) {
    if (value < 0 || static_cast<std::uint64_t>(value) > 0xffffffffull) {
      return std::unexpected(Error::malformed);
    }
    return static_cast<std::uint32_t>(value);
  }

  std::expected<ID, Error> read_id_left() {
    const auto client = client_.read();
    if (!client) {
      return std::unexpected(client.error());
    }
    const auto clock = left_clock_.read();
    if (!clock) {
      return std::unexpected(clock.error());
    }
    const auto value = clock_of(*clock);
    if (!value) {
      return std::unexpected(value.error());
    }
    return ID{*client, *value};
  }

  std::expected<ID, Error> read_id_right() {
    const auto client = client_.read();
    if (!client) {
      return std::unexpected(client.error());
    }
    const auto clock = right_clock_.read();
    if (!clock) {
      return std::unexpected(clock.error());
    }
    const auto value = clock_of(*clock);
    if (!value) {
      return std::unexpected(value.error());
    }
    return ID{*client, *value};
  }

  // readKey: a key clock below the number of keys seen so far names a cached key.
  std::expected<std::string_view, Error> key_view() {
    const auto key_clock = key_clock_.read();
    if (!key_clock) {
      return std::unexpected(key_clock.error());
    }
    if (*key_clock >= 0 && static_cast<std::size_t>(*key_clock) < cached_keys_.size()) {
      return std::string_view(cached_keys_[static_cast<std::size_t>(*key_clock)]);
    }
    auto key = strings_.read();
    if (!key) {
      return std::unexpected(key.error());
    }
    cached_keys_.push_back(std::move(*key));
    return std::string_view(cached_keys_.back());
  }

  Decoder rest_;
  IntDiffOptRleDecoder key_clock_;
  UintOptRleDecoder client_;
  IntDiffOptRleDecoder left_clock_;
  IntDiffOptRleDecoder right_clock_;
  RleDecoder info_;
  StringDecoder strings_;
  RleDecoder parent_info_;
  UintOptRleDecoder type_ref_;
  UintOptRleDecoder len_;
  std::pmr::memory_resource* memory_;
  std::pmr::vector<std::pmr::string> cached_keys_;
  std::uint64_t ds_cur_val_ = 0;
};

}