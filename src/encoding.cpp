// lib0/encoding.js (Encoder) and lib0/decoding.js (Decoder).
#include "ycpp/encoding.hpp"

#include <bit>

#include "ycpp/utf8.hpp"

namespace ycpp {

namespace {

constexpr std::uint64_t max_safe_integer = (std::uint64_t{1} << 53) - 1;
constexpr byte continuation_bit = 0x80;
constexpr byte sign_bit = 0x40;
constexpr std::size_t max_var_uint_bytes = 8;
constexpr std::size_t max_var_int_bytes = 8;

std::uint64_t magnitude_of(std::int64_t value) {
  return value < 0 ? ~static_cast<std::uint64_t>(value) + 1 : static_cast<std::uint64_t>(value);
}

std::int64_t apply_sign(std::uint64_t magnitude, bool negative) {
  return negative ? -static_cast<std::int64_t>(magnitude) : static_cast<std::int64_t>(magnitude);
}

std::uint64_t read_big_endian(std::span<const byte> bytes) {
  std::uint64_t value = 0;
  for (const byte current : bytes) {
    value = (value << 8) | current;
  }
  return value;
}

}

Encoder::Encoder(std::pmr::memory_resource* memory) : buffer_(memory) {}

void Encoder::write_big_endian(std::uint64_t value, std::size_t width) {
  byte bytes[8] = {};
  for (std::size_t index = 0; index < width; ++index) {
    bytes[index] = static_cast<byte>(value >> ((width - 1 - index) * 8));
  }
  buffer_.insert(buffer_.end(), bytes, bytes + width);
}

void Encoder::write_var_uint(std::uint64_t value) {
  while (value > 0x7f) {
    write_uint8(static_cast<byte>(continuation_bit | (value & 0x7f)));
    value >>= 7;
  }
  write_uint8(static_cast<byte>(value));
}

void Encoder::write_var_int(std::int64_t value) {
  write_var_int_parts(magnitude_of(value), value < 0);
}

void Encoder::write_var_int_parts(std::uint64_t remainder, bool negative) {
  const byte sign = negative ? sign_bit : byte{0};
  write_uint8(static_cast<byte>((remainder > 0x3f ? continuation_bit : byte{0}) | sign |
                                (remainder & 0x3f)));
  remainder >>= 6;
  while (remainder > 0) {
    write_uint8(static_cast<byte>((remainder > 0x7f ? continuation_bit : byte{0}) |
                                  (remainder & 0x7f)));
    remainder >>= 7;
  }
}

void Encoder::write_raw(std::span<const byte> value) {
  buffer_.insert(buffer_.end(), value.begin(), value.end());
}

void Encoder::write_var_string(std::string_view value) {
  write_var_uint(value.size());
  if (value.empty()) {
    return;
  }
  const auto* data = reinterpret_cast<const byte*>(value.data());
  buffer_.insert(buffer_.end(), data, data + value.size());
}

void Encoder::write_var_uint8_array(std::span<const byte> value) {
  write_var_uint(value.size());
  buffer_.insert(buffer_.end(), value.begin(), value.end());
}

void Encoder::write_uint8(byte value) { buffer_.push_back(value); }

void Encoder::write_float32(float value) {
  write_big_endian(std::bit_cast<std::uint32_t>(value), 4);
}

void Encoder::write_float64(double value) {
  write_big_endian(std::bit_cast<std::uint64_t>(value), 8);
}

void Encoder::write_big_int64(std::int64_t value) {
  write_big_endian(std::bit_cast<std::uint64_t>(value), 8);
}

Decoder::Decoder(std::span<const byte> data, std::pmr::memory_resource* memory)
    : data_(data), memory_(memory) {}

std::expected<std::span<const byte>, Error> Decoder::take(std::uint64_t count) {
  if (count > data_.size() - position_) {
    return std::unexpected(Error::truncated);
  }
  const auto taken = data_.subspan(position_, static_cast<std::size_t>(count));
  position_ += static_cast<std::size_t>(count);
  return taken;
}

std::expected<std::uint64_t, Error> Decoder::read_var_uint() {
  const std::size_t start = position_;
  std::uint64_t number = 0;
  std::uint64_t multiplier = 1;
  while (position_ < data_.size()) {
    if (position_ - start >= max_var_uint_bytes) {
      return std::unexpected(Error::malformed);
    }
    const byte current = data_[position_++];
    number += (current & 0x7f) * multiplier;
    multiplier *= 128;
    if ((current & continuation_bit) == 0) {
      if (number > max_safe_integer) {
        return std::unexpected(Error::malformed);
      }
      return number;
    }
  }
  return std::unexpected(Error::truncated);
}

std::expected<Decoder::VarInt, Error> Decoder::read_var_int_parts() {
  const std::size_t start = position_;
  const auto lead = take(1);
  if (!lead) {
    return std::unexpected(lead.error());
  }
  const byte first = (*lead)[0];
  const bool negative = (first & sign_bit) != 0;
  std::uint64_t remainder = first & 0x3f;
  if ((first & continuation_bit) == 0) {
    return VarInt{remainder, negative};
  }
  std::uint64_t multiplier = 64;
  while (position_ < data_.size()) {
    if (position_ - start >= max_var_int_bytes) {
      return std::unexpected(Error::malformed);
    }
    const byte current = data_[position_++];
    remainder += (current & 0x7f) * multiplier;
    multiplier *= 128;
    if ((current & continuation_bit) == 0) {
      if (remainder > max_safe_integer) {
        return std::unexpected(Error::malformed);
      }
      return VarInt{remainder, negative};
    }
  }
  return std::unexpected(Error::truncated);
}

std::expected<std::int64_t, Error> Decoder::read_var_int() {
  const auto parts = read_var_int_parts();
  if (!parts) {
    return std::unexpected(parts.error());
  }
  return apply_sign(parts->magnitude, parts->negative);
}

std::expected<std::string_view, Error> Decoder::read_var_string_view() {
  const auto length = read_var_uint();
  if (!length) {
    return std::unexpected(length.error());
  }
  const auto bytes = take(*length);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  const std::string_view text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
  if (!utf8::is_valid(text)) {
    return std::unexpected(Error::malformed);
  }
  return text;
}

std::expected<std::string_view, Error> Decoder::read_var_string_view_unchecked() {
  const auto length = read_var_uint();
  if (!length) {
    return std::unexpected(length.error());
  }
  const auto bytes = take(*length);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  return std::string_view(reinterpret_cast<const char*>(bytes->data()), bytes->size());
}

std::expected<std::pmr::string, Error> Decoder::read_var_string() {
  const auto text = read_var_string_view();
  if (!text) {
    return std::unexpected(text.error());
  }
  return std::pmr::string(*text, memory_);
}

std::expected<Decoder::CountedString, Error> Decoder::read_var_string_counted() {
  const auto length = read_var_uint();
  if (!length) {
    return std::unexpected(length.error());
  }
  const auto bytes = take(*length);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  const std::string_view text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
  // utf16_length rejects ill-formed bytes, so this one pass validates and counts the text together.
  const std::optional<std::uint32_t> units = utf8::utf16_length(text);
  if (!units.has_value()) {
    return std::unexpected(Error::malformed);
  }
  return CountedString{std::pmr::string(text, memory_), *units};
}

std::expected<std::pmr::vector<byte>, Error> Decoder::read_var_uint8_array() {
  const auto length = read_var_uint();
  if (!length) {
    return std::unexpected(length.error());
  }
  const auto bytes = take(*length);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  return std::pmr::vector<byte>(bytes->begin(), bytes->end(), memory_);
}

std::expected<std::span<const byte>, Error> Decoder::read_var_uint8_array_view() {
  const auto length = read_var_uint();
  if (!length) {
    return std::unexpected(length.error());
  }
  return take(*length);
}

std::expected<byte, Error> Decoder::read_uint8() {
  const auto taken = take(1);
  if (!taken) {
    return std::unexpected(taken.error());
  }
  return (*taken)[0];
}

std::expected<float, Error> Decoder::read_float32() {
  const auto bytes = take(4);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  return std::bit_cast<float>(static_cast<std::uint32_t>(read_big_endian(*bytes)));
}

std::expected<double, Error> Decoder::read_float64() {
  const auto bytes = take(8);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  return std::bit_cast<double>(read_big_endian(*bytes));
}

std::expected<std::int64_t, Error> Decoder::read_big_int64() {
  const auto bytes = take(8);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  return std::bit_cast<std::int64_t>(read_big_endian(*bytes));
}

std::expected<Any, Error> Decoder::read_nested(std::expected<Any, Error> (Decoder::*read)()) {
  if (depth_ == max_any_depth) {
    return std::unexpected(Error::malformed);
  }
  ++depth_;
  auto value = (this->*read)();
  --depth_;
  return value;
}

std::expected<Any, Error> Decoder::read_array() {
  const auto count = read_var_uint();
  if (!count) {
    return std::unexpected(count.error());
  }
  AnyArray array{std::pmr::vector<Any>(memory_)};
  for (std::uint64_t index = 0; index < *count; ++index) {
    const auto item = read_any();
    if (!item) {
      return std::unexpected(item.error());
    }
    array.items.push_back(std::move(*item));
  }
  return Any{std::move(array)};
}

std::expected<Any, Error> Decoder::read_map() {
  const auto count = read_var_uint();
  if (!count) {
    return std::unexpected(count.error());
  }
  AnyMap map{std::pmr::vector<std::pair<std::pmr::string, Any>>(memory_)};
  for (std::uint64_t index = 0; index < *count; ++index) {
    auto key = read_var_string();
    if (!key) {
      return std::unexpected(key.error());
    }
    auto item = read_any();
    if (!item) {
      return std::unexpected(item.error());
    }
    map.entries.emplace_back(std::move(*key), std::move(*item));
  }
  return Any{std::move(map)};
}

std::expected<Any, Error> Decoder::read_any() {
  const auto prefix = read_uint8();
  if (!prefix) {
    return std::unexpected(prefix.error());
  }
  switch (*prefix) {
    case 127:
      return Any{};
    case 126:
      return Any{nullptr};
    case 125: {
      // lib0 writes -0 as the single byte 0x40 (sign bit, no magnitude); an int64 cannot carry the
      // sign, so it comes back as the real -0, the way readVarInt's `sign * num` does in JS.
      const std::size_t start = position_;
      auto value = read_var_int();
      if (!value) {
        return std::unexpected(value.error());
      }
      if (*value == 0 && data_[start] == 0x40) {
        return Any{-0.0};
      }
      return Any{*value};
    }
    case 124:
      return read_float32().transform([](float value) { return Any{static_cast<double>(value)}; });
    case 123:
      return read_float64().transform([](double value) { return Any{value}; });
    case 122:
      return read_big_int64().transform([](std::int64_t value) { return Any{BigInt{value}}; });
    case 121:
      return Any{false};
    case 120:
      return Any{true};
    case 119:
      return read_var_string().transform([](std::pmr::string value) { return Any{std::move(value)}; });
    case 118:
      return read_nested(&Decoder::read_map);
    case 117:
      return read_nested(&Decoder::read_array);
    case 116:
      return read_var_uint8_array().transform(
          [](std::pmr::vector<byte> value) { return Any{Binary{std::move(value)}}; });
    default:
      return std::unexpected(Error::malformed);
  }
}

void RleEncoder::write(byte value) {
  if (count_ > 0 && state_ == value) {
    ++count_;
    return;
  }
  if (count_ > 0) {
    encoder_.write_var_uint(count_ - 1);
  }
  count_ = 1;
  encoder_.write_uint8(value);
  state_ = value;
}

void UintOptRleEncoder::flush() {
  if (count_ == 0) {
    return;
  }
  encoder_.write_var_int_parts(state_, count_ > 1);
  if (count_ > 1) {
    encoder_.write_var_uint(count_ - 2);
  }
  count_ = 0;
}

void UintOptRleEncoder::write(std::uint64_t value) {
  if (count_ > 0 && state_ == value) {
    ++count_;
    return;
  }
  flush();
  count_ = 1;
  state_ = value;
}

std::span<const byte> UintOptRleEncoder::bytes() {
  flush();
  return encoder_.bytes();
}

void IntDiffOptRleEncoder::flush() {
  if (count_ == 0) {
    return;
  }
  const bool run = count_ > 1;
  // lib0 computes diff * 2 + run in a JS number; the same value in two's complement, wrapping.
  const std::uint64_t encoded = static_cast<std::uint64_t>(diff_) * 2 + (run ? 1 : 0);
  const std::int64_t signed_value = static_cast<std::int64_t>(encoded);
  encoder_.write_var_int_parts(magnitude_of(signed_value), signed_value < 0);
  if (run) {
    encoder_.write_var_uint(count_ - 2);
  }
  count_ = 0;
}

void IntDiffOptRleEncoder::write(std::int64_t value) {
  const std::int64_t diff = static_cast<std::int64_t>(static_cast<std::uint64_t>(value) -
                                                       static_cast<std::uint64_t>(state_));
  if (count_ > 0 && diff_ == diff) {
    state_ = value;
    ++count_;
    return;
  }
  flush();
  count_ = 1;
  diff_ = diff;
  state_ = value;
}

std::span<const byte> IntDiffOptRleEncoder::bytes() {
  flush();
  return encoder_.bytes();
}

void StringEncoder::write(std::string_view value) {
  table_.append(value);
  const std::optional<std::uint32_t> units = utf8::utf16_length(value);
  lengths_.write(units.value_or(static_cast<std::uint32_t>(value.size())));
}

std::span<const byte> StringEncoder::bytes() {
  if (!flushed_) {
    output_.write_var_string(table_);
    output_.write_raw(lengths_.bytes());
    flushed_ = true;
  }
  return output_.bytes();
}

std::expected<byte, Error> RleDecoder::read() {
  if (count_ == 0) {
    if (decoder_.done()) {
      if (!started_) {
        return std::unexpected(Error::malformed);
      }
      count_ = -1;
    } else {
      const auto value = decoder_.read_uint8();
      if (!value) {
        return std::unexpected(Error::malformed);
      }
      state_ = *value;
      started_ = true;
      if (decoder_.done()) {
        count_ = -1;
      } else {
        const auto run = decoder_.read_var_uint();
        if (!run) {
          return std::unexpected(Error::malformed);
        }
        count_ = static_cast<std::int64_t>(*run) + 1;
      }
    }
  }
  --count_;
  return state_;
}

std::expected<std::uint64_t, Error> UintOptRleDecoder::read() {
  if (count_ == 0) {
    const auto parts = decoder_.read_var_int_parts();
    if (!parts) {
      return std::unexpected(Error::malformed);
    }
    state_ = parts->magnitude;
    count_ = 1;
    if (parts->negative) {
      const auto run = decoder_.read_var_uint();
      if (!run) {
        return std::unexpected(Error::malformed);
      }
      count_ = *run + 2;
    }
  }
  --count_;
  return state_;
}

std::expected<std::int64_t, Error> IntDiffOptRleDecoder::read() {
  if (count_ == 0) {
    const auto value = decoder_.read_var_int();
    if (!value) {
      return std::unexpected(Error::malformed);
    }
    const bool has_count = (*value & 1) != 0;
    diff_ = *value >> 1;
    count_ = 1;
    if (has_count) {
      const auto run = decoder_.read_var_uint();
      if (!run) {
        return std::unexpected(Error::malformed);
      }
      count_ = *run + 2;
    }
  }
  state_ += static_cast<std::uint64_t>(diff_);
  --count_;
  return static_cast<std::int64_t>(state_);
}

std::expected<void, Error> StringDecoder::start() {
  if (lengths_.has_value()) {
    return {};
  }
  const auto table = reader_.read_var_string_view_unchecked();
  if (!table) {
    return std::unexpected(Error::malformed);
  }
  table_ = std::span<const byte>(reinterpret_cast<const byte*>(table->data()), table->size());
  lengths_.emplace(reader_.rest(), memory_);
  return {};
}

// A string length is in UTF-16 code units (what JavaScript measures), so it is a code point count,
// not a byte count: a 4-byte UTF-8 code point is two units. A length that would cut a code point in
// half names a lone surrogate, which UTF-8 cannot hold.
std::optional<std::size_t> utf16_bytes(std::string_view text, std::uint64_t units) {
  std::size_t position = 0;
  std::uint64_t counted = 0;
  while (counted < units) {
    if (position >= text.size()) {
      return std::nullopt;
    }
    const auto lead = static_cast<unsigned char>(text[position]);
    std::size_t width = 0;
    std::uint64_t code_units = 1;
    if (lead < 0x80) {
      width = 1;
    } else if ((lead & 0xe0) == 0xc0) {
      width = 2;
    } else if ((lead & 0xf0) == 0xe0) {
      width = 3;
    } else if ((lead & 0xf8) == 0xf0) {
      width = 4;
      code_units = 2;
    } else {
      return std::nullopt;
    }
    if (position + width > text.size() || counted + code_units > units) {
      return std::nullopt;
    }
    for (std::size_t index = 1; index < width; ++index) {
      if ((static_cast<unsigned char>(text[position + index]) & 0xc0) != 0x80) {
        return std::nullopt;
      }
    }
    position += width;
    counted += code_units;
  }
  return position;
}

std::expected<std::string_view, Error> StringDecoder::read_view() {
  const auto started = start();
  if (!started) {
    return std::unexpected(started.error());
  }
  const auto length = lengths_->read();
  if (!length) {
    return std::unexpected(Error::malformed);
  }
  const std::string_view table(reinterpret_cast<const char*>(table_.data()), table_.size());
  const std::optional<std::size_t> bytes = utf16_bytes(table.substr(position_), *length);
  if (!bytes.has_value()) {
    return std::unexpected(Error::malformed);
  }
  const auto cut = table_.subspan(position_, *bytes);
  position_ += *bytes;
  const std::string_view text(reinterpret_cast<const char*>(cut.data()), cut.size());
  if (!utf8::is_valid(text)) {
    return std::unexpected(Error::malformed);
  }
  return text;
}

std::expected<std::pmr::string, Error> StringDecoder::read() {
  const auto text = read_view();
  if (!text) {
    return std::unexpected(text.error());
  }
  return std::pmr::string(*text, memory_);
}

}
