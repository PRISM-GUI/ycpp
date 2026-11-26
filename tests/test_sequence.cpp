// The list core against Yjs: tests/fixtures/sequence.json replays Y.Array operations recorded in
// node (tests/differential/gen_sequence.mjs), plus the search-marker path over a long append run.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdio>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/json.hpp"
#include "ycpp/state_vector.hpp"

namespace {

using ycpp::Any;
using ycpp::AnyArray;
using ycpp::AnyMap;
using ycpp::Binary;
using ycpp::byte;
using ycpp::Doc;
using ycpp::Encoder;
using ycpp::Error;

std::string read_text_file(const std::string& path) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  REQUIRE(file != nullptr);
  std::string text;
  char buffer[4096];
  std::size_t read = 0;
  while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
    text.append(buffer, read);
  }
  std::fclose(file);
  return text;
}

int hex_digit(char letter) {
  if (letter >= '0' && letter <= '9') {
    return letter - '0';
  }
  if (letter >= 'a' && letter <= 'f') {
    return letter - 'a' + 10;
  }
  return letter >= 'A' && letter <= 'F' ? letter - 'A' + 10 : -1;
}

std::vector<byte> decode_hex(std::string_view hex) {
  std::vector<byte> bytes;
  bytes.reserve(hex.size() / 2);
  for (std::size_t index = 0; index + 1 < hex.size(); index += 2) {
    bytes.push_back(static_cast<byte>(hex_digit(hex[index]) * 16 + hex_digit(hex[index + 1])));
  }
  return bytes;
}

std::string text_of(std::string_view hex) {
  const std::vector<byte> bytes = decode_hex(hex);
  return std::string(bytes.begin(), bytes.end());
}

const Any& member(const Any& value, std::string_view key) {
  for (const auto& entry : value.as_map().entries) {
    if (entry.first == key) {
      return entry.second;
    }
  }
  REQUIRE_MESSAGE(false, "missing member");
  return value;
}

std::vector<byte> encoded_state_vector(const Doc& doc) {
  Encoder encoder;
  doc.state_vector().encode(encoder);
  return {encoder.bytes().begin(), encoder.bytes().end()};
}

std::vector<Any> values_of(const Any& values) {
  return {values.as_array().items.begin(), values.as_array().items.end()};
}

std::string list_json(const Doc& doc) {
  const std::vector<Any> items = doc.sequence_slice(std::nullopt, "root", 0, std::numeric_limits<std::ptrdiff_t>::max());
  return ycpp::to_json(Any{AnyArray{std::pmr::vector<Any>(items.begin(), items.end())}});
}

std::string slice_json(const std::vector<Any>& items) {
  return ycpp::to_json(Any{AnyArray{std::pmr::vector<Any>(items.begin(), items.end())}});
}

const Any& case_named(const Any& root, std::string_view name) {
  for (const Any& entry : member(root, "cases").as_array().items) {
    if (member(entry, "name").as_string() == name) {
      return entry;
    }
  }
  REQUIRE_MESSAGE(false, "missing case");
  return root;
}

Any load_fixture() {
  const std::string text = read_text_file(std::string(TEST_FIXTURE_DIR) + "/sequence.json");
  const std::expected<Any, Error> parsed = ycpp::parse_json(text);
  REQUIRE_MESSAGE(parsed.has_value(), "sequence.json does not parse");
  return *parsed;
}

void check_tail(const Any& entry, const Doc& doc) {
  CHECK_EQ(encoded_state_vector(doc), decode_hex(member(entry, "state_vector").as_string()));
  CHECK_EQ(doc.encode_state_as_update(), decode_hex(member(entry, "state").as_string()));
  CHECK_EQ(list_json(doc), text_of(member(entry, "json").as_string()));
  for (const Any& sample : member(entry, "gets").as_array().items) {
    const std::size_t index = static_cast<std::size_t>(member(sample, "index").as_integer());
    const std::optional<Any> value = doc.sequence_get(std::nullopt, "root", index);
    REQUIRE_MESSAGE(value.has_value(), "get returned nothing");
    CHECK_EQ(ycpp::to_json(*value), text_of(member(sample, "value").as_string()));
  }
  for (const Any& sample : member(entry, "slices").as_array().items) {
    const auto start = static_cast<std::ptrdiff_t>(member(sample, "start").as_integer());
    const auto end = static_cast<std::ptrdiff_t>(member(sample, "end").as_integer());
    CHECK_EQ(slice_json(doc.sequence_slice(std::nullopt, "root", start, end)),
             text_of(member(sample, "json").as_string()));
  }
}

}

TEST_CASE("the list core matches yjs on random inserts and deletes") {
  const Any root = load_fixture();
  const Any& entry = case_named(root, "random_ops");
  Doc doc(100, true);
  for (const Any& op : member(entry, "ops").as_array().items) {
    const auto index = static_cast<std::size_t>(member(op, "index").as_integer());
    if (member(op, "kind").as_string() == "insert") {
      const std::vector<Any> values = values_of(member(op, "values"));
      CHECK(doc.sequence_insert(std::nullopt, "root", index, values));
    } else {
      const auto length = static_cast<std::size_t>(member(op, "length").as_integer());
      CHECK(doc.sequence_erase(std::nullopt, "root", index, length));
    }
    REQUIRE_EQ(doc.sequence_length(std::nullopt, "root"),
               static_cast<std::size_t>(member(op, "len").as_integer()));
    REQUIRE_EQ(list_json(doc), text_of(member(op, "json").as_string()));
  }
  check_tail(entry, doc);
}

TEST_CASE("a long append run stays on the search markers") {
  const Any root = load_fixture();
  const Any& entry = case_named(root, "append_run");
  Doc doc(101, true);
  for (const Any& value : member(entry, "index").as_array().items) {
    const std::size_t index = doc.sequence_length(std::nullopt, "root");
    CHECK(doc.sequence_insert(std::nullopt, "root", index, std::span<const Any>(&value, 1)));
  }
  check_tail(entry, doc);
}

TEST_CASE("binary values keep their own content") {
  const Any root = load_fixture();
  const Any& entry = case_named(root, "binary_values");
  Doc doc(102, true);
  const Any first = Any{std::int64_t{1}};
  const Any bytes = Any{Binary{std::pmr::vector<byte>{1, 2, 255}}};
  const Any after = Any{"after"};
  const Any kept[] = {first, bytes, after};
  CHECK(doc.sequence_insert(std::nullopt, "root", 0, kept));
  const Any empty = Any{Binary{std::pmr::vector<byte>{}}};
  CHECK(doc.sequence_insert(std::nullopt, "root", 1, std::span<const Any>(&empty, 1)));
  check_tail(entry, doc);
}

TEST_CASE("a position past the end is refused") {
  Doc doc(103, true);
  const Any value = Any{std::int64_t{1}};
  CHECK(doc.sequence_insert(std::nullopt, "root", 0, std::span<const Any>(&value, 1)));
  CHECK_FALSE(doc.sequence_insert(std::nullopt, "root", 2, std::span<const Any>(&value, 1)));
  CHECK_FALSE(doc.sequence_erase(std::nullopt, "root", 1, 1));
  CHECK_FALSE(doc.sequence_erase(std::nullopt, "root", 0, 2));
  CHECK_EQ(doc.sequence_length(std::nullopt, "root"), 1u);
  CHECK_FALSE(doc.sequence_get(std::nullopt, "root", 1).has_value());
}

TEST_CASE("search markers stay right when a remote change shifts the list") {
  // The markers a few local lookups leave behind must not survive a remote insert in front of them,
  // or the next local edit lands at the wrong place.
  Doc local(1, true);
  for (std::size_t index = 0; index < 10; ++index) {
    const Any value = Any{static_cast<std::int64_t>(index)};
    REQUIRE(local.sequence_insert(std::nullopt, "list", index, std::span<const Any>(&value, 1)));
  }
  for (std::size_t index = 0; index < 10; ++index) {
    REQUIRE(local.sequence_get(std::nullopt, "list", index).has_value());
  }
  const std::vector<byte> base = local.encode_state_as_update();

  Doc remote(2, true);
  REQUIRE(remote.apply_update(base).has_value());
  const Any front = Any{std::int64_t{99}};
  REQUIRE(remote.sequence_insert(std::nullopt, "list", 0, std::span<const Any>(&front, 1)));
  const std::vector<byte> update = remote.encode_state_as_update(local.state_vector());
  REQUIRE(local.apply_update(update).has_value());

  Doc fresh(3, true);
  REQUIRE(fresh.apply_update(base).has_value());
  REQUIRE(fresh.apply_update(update).has_value());

  const Any inserted = Any{"x"};
  REQUIRE(local.sequence_insert(std::nullopt, "list", 5, std::span<const Any>(&inserted, 1)));
  REQUIRE(fresh.sequence_insert(std::nullopt, "list", 5, std::span<const Any>(&inserted, 1)));
  CHECK_EQ(local.sequence_length(std::nullopt, "list"), 12u);
  CHECK(local.sequence_slice(std::nullopt, "list", 0, 12) ==
        fresh.sequence_slice(std::nullopt, "list", 0, 12));
}
