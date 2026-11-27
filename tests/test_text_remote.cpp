// Smallest text sessions where the replay of tests/fixtures/text_sessions.json and the values Yjs
// recorded in it disagree. The expected values below come from node 22 + yjs 13.6.33, driving the
// same two peers (client ids 900 and 901) in the same order; the update bytes are inline.
//
// What the investigation found: gen_text_sessions.mjs records `finals` after its final convergence
// exchange, while tests/test_differential.cpp replays only the in-session updates. The two are
// different sync points, so the text checks there can never pass, in ycpp or in Yjs. Replaying all
// 50 committed sessions step by step reproduces Yjs exactly.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <doctest.h>

#include "ycpp/any.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/text.hpp"

using namespace ycpp;

namespace {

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

std::string hex_of(std::span<const byte> bytes) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string text;
  text.reserve(bytes.size() * 2);
  for (const byte value : bytes) {
    text.push_back(digits[value >> 4]);
    text.push_back(digits[value & 0x0f]);
  }
  return text;
}

std::string text_of(Doc& doc) { return doc.text("root").to_string(); }

AnyMap bold() {
  AnyMap attributes;
  attributes.entries.emplace_back(std::pmr::string("bold"), Any{true});
  return attributes;
}

}  // namespace

TEST_CASE("a replayed session is not converged until the peers exchange") {
  // Two peers, one insert each, no sync during the session: the smallest session whose replay
  // differs from the converged `finals` the fixture records.
  Doc first(900, false);
  Doc second(901, false);
  REQUIRE(first.apply_update(unhex("0101840700040104726f6f74016100")).has_value());
  REQUIRE(second.apply_update(unhex("0101850700040104726f6f74016200")).has_value());

  CHECK_EQ(text_of(first), "a");
  CHECK_EQ(text_of(second), "b");

  const std::vector<byte> from_first = first.encode_state_as_update();
  const std::vector<byte> from_second = second.encode_state_as_update();
  REQUIRE(first.apply_update(from_second).has_value());
  REQUIRE(second.apply_update(from_first).has_value());

  CHECK_EQ(text_of(first), "ab");
  CHECK_EQ(text_of(second), "ab");
  CHECK_EQ(hex_of(first.encode_state_as_update()),
           "0201850700040104726f6f74016201840700040104726f6f74016100");
}

TEST_CASE("formatting inside a surrogate pair does not converge, in yjs either") {
  // doc 901 formats [1, 3) and then [2, 3) of "a😀b": the second range starts between the
  // two UTF-16 units of the emoji, a position neither implementation defines. Yjs leaves peer 900
  // with "a😀b" and peer 901 with "a\ufffd\ufffdb", and their states stay different after a
  // full exchange - ycpp reproduces all four values byte for byte, so this edge cannot explain a
  // ycpp-vs-yjs text difference either. Committed fixture sessions 17 and 19 land on this same
  // undefined edge, in the other direction.
  Doc writer(900, false);
  Doc editor(901, false);
  writer.text("root").insert(0, "a😀b");
  REQUIRE_EQ(writer.text("root").length(), 4u);
  REQUIRE(editor.apply_update(writer.encode_state_as_update()).has_value());

  REQUIRE(editor.text("root").format(1, 2, bold()).has_value());
  REQUIRE(editor.text("root").format(2, 1, bold()).has_value());

  CHECK_EQ(text_of(writer), "a😀b");
  CHECK_EQ(text_of(editor), "a\ufffd\ufffdb");

  const std::vector<byte> from_writer = writer.encode_state_as_update();
  const std::vector<byte> from_editor = editor.encode_state_as_update();
  REQUIRE(writer.apply_update(from_editor).has_value());
  REQUIRE(editor.apply_update(from_writer).has_value());

  // Same split as yjs: the peer that held the whole emoji keeps it, the editing peer keeps the
  // replacement characters, and the two encoded states differ for good.
  CHECK_EQ(text_of(writer), "a😀b");
  CHECK_EQ(text_of(editor), "a\ufffd\ufffdb");
  CHECK_NE(writer.encode_state_as_update(), editor.encode_state_as_update());
  CHECK_EQ(hex_of(writer.encode_state_as_update()),
           "0202850700c684070084070104626f6c640474727565c684070284070304626f6c64046e756c6"
           "c03840700040104726f6f7401618484070004f09f988084840702016200");
  CHECK_EQ(hex_of(editor.encode_state_as_update()),
           "0202850700c684070084070104626f6c640474727565c684070284070304626f6c64046e756c6"
           "c03840700040104726f6f7401618484070006efbfbdefbfbd84840702016200");
}
