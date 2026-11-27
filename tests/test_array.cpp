// ArrayRef: local editing, delivery-order independence and Yjs byte parity.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/array.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/json.hpp"

using namespace ycpp;

namespace {

std::string hex_of(std::span<const byte> bytes) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string text;
  for (const byte value : bytes) {
    text.push_back(digits[value >> 4]);
    text.push_back(digits[value & 0x0f]);
  }
  return text;
}

}  // namespace

TEST_CASE("an array inserts, reads, slices and erases") {
  Doc doc(1);
  ArrayRef arr = doc.array("arr");
  REQUIRE(arr.connected());

  const std::vector<Any> values{Any{std::int64_t{1}}, Any{std::string_view("x")}, Any{true}};
  CHECK(arr.insert(0, values));
  CHECK_EQ(arr.length(), 3u);
  CHECK_EQ(arr.to_json(), "[1,\"x\",true]");
  REQUIRE(arr.get(1).has_value());
  CHECK_EQ(arr.get(1)->as_string(), "x");
  CHECK_FALSE(arr.get(3).has_value());

  CHECK(arr.push_back(Any{std::string_view("tail")}));
  CHECK(arr.erase(1, 1));
  CHECK_EQ(arr.length(), 3u);
  CHECK_EQ(arr.to_json(), "[1,true,\"tail\"]");
  CHECK_EQ(arr.slice(-1, 3).size(), 1u);
  CHECK_EQ(arr.slice(-1, 3)[0].as_string(), "tail");
}

TEST_CASE("a local array session encodes exactly like yjs") {
  Doc doc(1);
  ArrayRef arr = doc.array("arr");
  const std::vector<Any> values{Any{std::int64_t{1}}, Any{std::string_view("x")}, Any{true}};
  REQUIRE(arr.insert(0, values));
  CHECK_EQ(hex_of(doc.encode_state_as_update()), "01010100080103617272037d017701787800");

  REQUIRE(arr.push_back(Any{std::string_view("tail")}));
  REQUIRE(arr.erase(1, 1));
  CHECK_EQ(arr.to_json(), "[1,true,\"tail\"]");
  CHECK_EQ(hex_of(doc.encode_state_as_update()),
           "01030100080103617272017d0181010001880101027877047461696c0101010101");
}

TEST_CASE("concurrent inserts at one index agree whatever the delivery order") {
  // yjs: two peers insert "A" (client 10) and "B" (client 20) at index 0; both end with ["A","B"].
  for (const bool reverse : {false, true}) {
    Doc first(10);
    Doc second(20);
    REQUIRE(first.array("a").push_back(Any{std::string_view("A")}));
    REQUIRE(second.array("a").push_back(Any{std::string_view("B")}));
    std::vector<std::vector<byte>> updates{first.encode_state_as_update(),
                                           second.encode_state_as_update()};
    if (reverse) {
      std::swap(updates[0], updates[1]);
    }
    for (const std::vector<byte>& update : updates) {
      REQUIRE(first.apply_update(update).has_value());
      REQUIRE(second.apply_update(update).has_value());
    }
    CHECK_EQ(first.array("a").to_json(), "[\"A\",\"B\"]");
    CHECK_EQ(second.array("a").to_json(), "[\"A\",\"B\"]");
    CHECK_EQ(hex_of(first.encode_state_as_update()),
             "020114000801016101770142010a00080101610177014100");
  }
}

TEST_CASE("a detached array handle stays inert") {
  ArrayRef arr;
  CHECK_FALSE(arr.connected());
  CHECK_EQ(arr.length(), 0u);
  CHECK_FALSE(arr.get(0).has_value());
  CHECK_FALSE(arr.insert(0, {}));
  CHECK_EQ(arr.to_json(), "[]");
}

namespace {

std::string read_fixture(const std::string& path) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  REQUIRE_MESSAGE(file != nullptr, "cannot open " << path);
  std::string text;
  char chunk[4096];
  std::size_t read = 0;
  while ((read = std::fread(chunk, 1, sizeof(chunk), file)) != 0) {
    text.append(chunk, read);
  }
  std::fclose(file);
  return text;
}

std::vector<byte> unhex(std::string_view text) {
  auto digit = [](char value) -> std::uint8_t {
    if (value >= '0' && value <= '9') {
      return static_cast<std::uint8_t>(value - '0');
    }
    if (value >= 'a' && value <= 'f') {
      return static_cast<std::uint8_t>(value - 'a' + 10);
    }
    return 0;
  };
  std::vector<byte> bytes;
  bytes.reserve(text.size() / 2);
  for (std::size_t index = 0; index + 1 < text.size(); index += 2) {
    bytes.push_back(static_cast<byte>(digit(text[index]) * 16 + digit(text[index + 1])));
  }
  return bytes;
}

std::string unhex_text(std::string_view text) {
  const std::vector<byte> bytes = unhex(text);
  return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

const Any& field(const Any& value, std::string_view key) {
  for (const auto& entry : value.as_map().entries) {
    if (entry.first == key) {
      return entry.second;
    }
  }
  REQUIRE_MESSAGE(false, "missing field " << key);
  return value;
}

}  // namespace

// tests/differential/gen_array_sessions.mjs: random multi-peer Yjs array sessions replayed here.
TEST_CASE("yjs array sessions replay to the same content and state") {
  const std::string text = read_fixture(std::string(TEST_FIXTURE_DIR) + "/array_sessions.json");
  const auto parsed = parse_json(text);
  REQUIRE(parsed.has_value());

  std::size_t contents = 0;
  std::size_t states = 0;
  std::size_t total = 0;
  for (const Any& entry : field(*parsed, "sessions").as_array().items) {
    const bool gc = field(entry, "gc").as_bool();
    const std::size_t peers = static_cast<std::size_t>(field(entry, "peers").as_integer());
    std::vector<Doc> docs;
    for (std::size_t peer = 0; peer < peers; ++peer) {
      docs.emplace_back(700 + peer, gc);
    }
    for (const Any& update : field(entry, "updates").as_array().items) {
      const auto& pair = update.as_array().items;
      const std::size_t peer = static_cast<std::size_t>(pair[0].as_integer());
      REQUIRE(docs[peer].apply_update(unhex(pair[1].as_string())).has_value());
    }
    for (int round = 0; round < 2; ++round) {
      std::vector<std::vector<byte>> states_per_peer;
      for (Doc& doc : docs) {
        states_per_peer.push_back(doc.encode_state_as_update());
      }
      for (Doc& doc : docs) {
        for (const std::vector<byte>& state : states_per_peer) {
          (void)doc.apply_update(state);
        }
      }
    }

    const std::vector<byte> expected_state = unhex(field(entry, "state").as_string());
    const auto& finals = field(entry, "finals").as_array().items;
    for (std::size_t peer = 0; peer < peers; ++peer) {
      ++total;
      if (docs[peer].array("a").to_json() == unhex_text(finals[peer].as_string())) {
        ++contents;
      }
      if (docs[peer].encode_state_as_update() == expected_state) {
        ++states;
      }
    }
  }
  MESSAGE(contents << "/" << total << " array contents and " << states << "/" << total
                   << " states match yjs");
  CHECK_EQ(contents, total);
  CHECK_EQ(states, total);
}
