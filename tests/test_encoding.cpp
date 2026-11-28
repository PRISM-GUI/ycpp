// Byte layouts checked against lib0/encoding.js and lib0/decoding.js.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ycpp/encoding.hpp"

using namespace ycpp;

namespace {

std::vector<byte> to_bytes(std::span<const byte> span) {
  return {span.begin(), span.end()};
}

template <class T>
T value_of(std::expected<T, Error> result) {
  REQUIRE(result.has_value());
  return *result;
}

constexpr byte ascii(char c) {
  return static_cast<byte>(c);
}

}

TEST_CASE("var uint encodes 7 bit groups") {
  const std::vector<std::pair<std::uint64_t, std::vector<byte>>> vectors = {
      {0, {0x00}},
      {127, {0x7f}},
      {128, {0x80, 0x01}},
      {16384, {0x80, 0x80, 0x01}},
      {9007199254740992, {0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x10}},
  };
  for (const auto& [value, expected] : vectors) {
    INFO("value ", value);
    Encoder encoder;
    encoder.write_var_uint(value);
    CHECK(to_bytes(encoder.bytes()) == expected);
  }
}

TEST_CASE("var uint decodes until the continuation bit clears") {
  const std::vector<byte> data = {0x80, 0x80, 0x01};
  Decoder decoder(data);
  CHECK_EQ(value_of(decoder.read_var_uint()), 16384u);
  CHECK(decoder.done());
}

TEST_CASE("var int encodes sign and continuation") {
  const std::vector<std::pair<std::int64_t, std::vector<byte>>> vectors = {
      {0, {0x00}},
      {1, {0x01}},
      {42, {0x2a}},
      {-1, {0x41}},
      {-42, {0x6a}},
      {63, {0x3f}},
      {-63, {0x7f}},
      {64, {0x80, 0x01}},
      {-64, {0xc0, 0x01}},
      {1000000, {0x80, 0x89, 0x7a}},
      {-1000000, {0xc0, 0x89, 0x7a}},
      {1234567890123, {0x8b, 0x93, 0xd8, 0x9f, 0xee, 0x47}},
      {-1234567890123, {0xcb, 0x93, 0xd8, 0x9f, 0xee, 0x47}},
  };
  for (const auto& [value, expected] : vectors) {
    INFO("value ", value);
    Encoder encoder;
    encoder.write_var_int(value);
    CHECK(to_bytes(encoder.bytes()) == expected);
  }
}

TEST_CASE("var int decodes negative zero as zero") {
  const std::vector<byte> data = {0x40};
  Decoder decoder(data);
  CHECK_EQ(value_of(decoder.read_var_int()), 0);
  CHECK(decoder.done());
}

TEST_CASE("var string encodes utf8 with a byte length") {
  struct Vector {
    std::string_view text;
    std::vector<byte> bytes;
  };
  const std::vector<Vector> vectors = {
      {"", {0x00}},
      {"hello", {0x05, ascii('h'), ascii('e'), ascii('l'), ascii('l'), ascii('o')}},
      {"héllo", {0x06, 0x68, 0xc3, 0xa9, 0x6c, 0x6c, 0x6f}},
      {"Jürgen", {0x07, 0x4a, 0xc3, 0xbc, 0x72, 0x67, 0x65, 0x6e}},
      {"😀", {0x04, 0xf0, 0x9f, 0x98, 0x80}},
      {"a😀b", {0x06, 0x61, 0xf0, 0x9f, 0x98, 0x80, 0x62}},
  };
  for (const auto& vector : vectors) {
    INFO("text ", vector.text);
    Encoder encoder;
    encoder.write_var_string(vector.text);
    CHECK(to_bytes(encoder.bytes()) == vector.bytes);

    Decoder decoder(vector.bytes);
    CHECK_EQ(std::string_view(value_of(decoder.read_var_string())), vector.text);
    CHECK(decoder.done());
  }
}

TEST_CASE("var uint8 array is a length followed by the bytes") {
  Encoder encoder;
  encoder.write_var_uint8_array(std::vector<byte>{0, 1, 2, 255});
  const std::vector<byte> expected = {0x04, 0x00, 0x01, 0x02, 0xff};
  CHECK(to_bytes(encoder.bytes()) == expected);

  Decoder decoder(expected);
  const std::vector<byte> payload = {0x00, 0x01, 0x02, 0xff};
  CHECK(to_bytes(value_of(decoder.read_var_uint8_array())) == payload);
  CHECK(decoder.done());
}

TEST_CASE("fixed width values are big endian") {
  Encoder encoder;
  encoder.write_uint8(0xff);
  encoder.write_float32(1.5f);
  encoder.write_float64(1.5);
  encoder.write_big_int64(std::int64_t{1} << 40);
  const std::vector<byte> expected = {
      0xff,
      0x3f, 0xc0, 0x00, 0x00,
      0x3f, 0xf8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
  };
  CHECK(to_bytes(encoder.bytes()) == expected);

  Decoder decoder(expected);
  CHECK_EQ(value_of(decoder.read_uint8()), 0xff);
  CHECK_EQ(value_of(decoder.read_float32()), 1.5f);
  CHECK_EQ(value_of(decoder.read_float64()), 1.5);
  CHECK_EQ(value_of(decoder.read_big_int64()), std::int64_t{1} << 40);
  CHECK(decoder.done());
}

TEST_CASE("truncated input reports truncated") {
  SUBCASE("empty input") {
    const std::vector<byte> empty;
    Decoder decoder(empty);
    CHECK(decoder.read_var_uint() == std::unexpected(Error::truncated));
    CHECK(decoder.read_var_int() == std::unexpected(Error::truncated));
    CHECK(decoder.read_var_string() == std::unexpected(Error::truncated));
    CHECK(decoder.read_var_uint8_array() == std::unexpected(Error::truncated));
    CHECK(decoder.read_uint8() == std::unexpected(Error::truncated));
    CHECK(decoder.read_float32() == std::unexpected(Error::truncated));
    CHECK(decoder.read_float64() == std::unexpected(Error::truncated));
    CHECK(decoder.read_big_int64() == std::unexpected(Error::truncated));
    CHECK(decoder.read_any() == std::unexpected(Error::truncated));
  }

  SUBCASE("continuation bit set at the end") {
    const std::vector<byte> data = {0x80};
    Decoder decoder(data);
    CHECK(decoder.read_var_uint() == std::unexpected(Error::truncated));
    Decoder other(data);
    CHECK(other.read_var_int() == std::unexpected(Error::truncated));
  }

  SUBCASE("string shorter than its length") {
    const std::vector<byte> data = {0x03, ascii('a')};
    Decoder decoder(data);
    CHECK(decoder.read_var_string() == std::unexpected(Error::truncated));
  }

  SUBCASE("binary shorter than its length") {
    const std::vector<byte> data = {0x03, 0x01};
    Decoder decoder(data);
    CHECK(decoder.read_var_uint8_array() == std::unexpected(Error::truncated));
  }

  SUBCASE("fixed width cut short") {
    const std::vector<byte> data = {0x00, 0x00, 0x00};
    Decoder decoder(data);
    CHECK(decoder.read_float32() == std::unexpected(Error::truncated));
    Decoder big(data);
    CHECK(big.read_big_int64() == std::unexpected(Error::truncated));
    Decoder wide(data);
    CHECK(wide.read_float64() == std::unexpected(Error::truncated));
  }

  SUBCASE("array with missing elements") {
    const std::vector<byte> data = {0x75, 0x02};
    Decoder decoder(data);
    CHECK(decoder.read_any() == std::unexpected(Error::truncated));
  }
}

TEST_CASE("done tracks the read position") {
  const std::vector<byte> data = {0x05, 0x01, 0x02};
  Decoder decoder(data);
  CHECK(!decoder.done());
  value_of(decoder.read_var_uint());
  CHECK(!decoder.done());
  value_of(decoder.read_uint8());
  value_of(decoder.read_uint8());
  CHECK(decoder.done());
}

TEST_CASE("over-long varints are malformed") {
  const std::vector<byte> padded_int = {0x80, 0x80, 0x80, 0x80, 0x80,
                                        0x80, 0x80, 0x80, 0x80, 0x04};
  Decoder int_decoder(padded_int);
  CHECK(int_decoder.read_var_int() == std::unexpected(Error::malformed));

  const std::vector<byte> padded_uint = {0x80, 0x80, 0x80, 0x80, 0x80,
                                         0x80, 0x80, 0x80, 0x00};
  Decoder uint_decoder(padded_uint);
  CHECK(uint_decoder.read_var_uint() == std::unexpected(Error::malformed));
}

TEST_CASE("a wire length beyond the buffer is truncated") {
  // Length 2^32 + 1 followed by one byte: no size_t truncation may turn this into a one byte read.
  const std::vector<byte> data = {0x81, 0x80, 0x80, 0x80, 0x10, 0xaa};
  Decoder string_decoder(data);
  CHECK(string_decoder.read_var_string() == std::unexpected(Error::truncated));
  Decoder array_decoder(data);
  CHECK(array_decoder.read_var_uint8_array() == std::unexpected(Error::truncated));
}

TEST_CASE("read_var_string rejects malformed utf-8") {
  // Length 2, bytes C0 22: an invalid lead byte followed by a quote, which must never come back raw.
  const std::vector<byte> data = {0x02, 0xc0, 0x22};
  Decoder decoder(data);
  CHECK(decoder.read_var_string() == std::unexpected(Error::malformed));
}
