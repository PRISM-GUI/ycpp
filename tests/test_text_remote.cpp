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
#include "ycpp/json.hpp"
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

TEST_CASE("a contextless formatting cleanup stops at the first visible item") {
  // Shrunk from fixture session 1. Peer 900 opens a color=red run, a bold run and an italic run, then
  // deletes one unit inside "ïve ", which splits that string item and leaves a gap. Walking left from
  // the gap must stop at the first visible item; yjs deletes nothing, while a walk that runs on to the
  // head of the list deletes the three items that open the earlier runs and erases their attributes
  // from the delta.
  Doc doc(900, false);
  for (const std::string_view update :
       {"0103840700060104726f6f7405636f6c6f7205227265642285840700117b22696d616765223a22612e"
        "706e67227d8684070105636f6c6f72046e756c6c00",
        "01038407038684070204626f6c64047472756585840703117b22696d616765223a22612e706e67227d"
        "8684070404626f6c64046e756c6c00",
        "0103840706c6840702840703066974616c69630474727565c5840706840703117b22666f726d756c61"
        "223a22785e32227dc6840707840703066974616c6963046e756c6c00",
        "010184070984840705076e61c3af76652000", "00018407010b01"}) {
    REQUIRE(doc.apply_update(unhex(update)).has_value());
  }

  CHECK_EQ(text_of(doc), "nave ");
  CHECK_EQ(hex_of(doc.encode_state_as_update()),
           "010c840700060104726f6f7405636f6c6f7205227265642285840700117b22696d616765223a22612e"
           "706e67227d8684070105636f6c6f72046e756c6c8684070204626f6c64047472756585840703117b22"
           "696d616765223a22612e706e67227d8684070404626f6c64046e756c6cc6840702840703066974616c"
           "69630474727565c5840706840703117b22666f726d756c61223a22785e32227dc68407078407030669"
           "74616c6963046e756c6c84840705026e618484070a02c3af8484070b03766520018407010b01");
  const std::vector<Any> ops = doc.text("root").to_delta();
  CHECK_EQ(to_json(Any{AnyArray{std::pmr::vector<Any>(ops.begin(), ops.end())}}),
           "[{\"insert\":{\"image\":\"a.png\"},\"attributes\":{\"color\":\"red\"}},{\"insert\":"
           "{\"formula\":\"x^2\"},\"attributes\":{\"italic\":true}},{\"insert\":{\"image\":\"a.png\"},"
           "\"attributes\":{\"bold\":true}},{\"insert\":\"nave \"}]");
}

TEST_CASE("adjacent pending delete ranges are merged before they split the text") {
  // Shrunk from fixture session 7 replayed in its shuffled order (gc off). Two updates delete clocks
  // 4 and 5 of the item "a😀b" before its structs arrive. Applied one range at a time they split the
  // string between the two UTF-16 units of the emoji, and both halves become U+FFFD. Yjs re-encodes
  // its pending delete set, which merges the two ranges into 4+2, so it splits in front of the emoji
  // and after it and the code point survives.
  Doc doc(999, false);
  (void)doc.text("root");
  for (const std::string_view update : {"000186070204010805", "010186070184860700015a00",
                                        "00018607010501",
                                        "01038607028686070105636f6c6f72052272656422848607020661f09f"
                                        "9880628686070605636f6c6f72046e756c6c00",
                                        "0101860700040104726f6f74017800"}) {
    REQUIRE(doc.apply_update(unhex(update)).has_value());
  }

  CHECK_EQ(text_of(doc), "xZab");
  CHECK_EQ(hex_of(doc.encode_state_as_update()),
           "0106860700040104726f6f7402785a8686070105636f6c6f720522726564228486070201618486070304"
           "f09f98808486070501628686070605636f6c6f72046e756c6c0186070204020805");
}

TEST_CASE("a duplicate struct splits the items its origins point into") {
  // Shrunk from fixture session 153 replayed in its shuffled order (gc off). The third update
  // re-sends 900:28+2, a struct the document already has, whose origin sits on the high surrogate of
  // the item "a\U0001F600b". Yjs asks a struct for its missing origins before it decides the struct is
  // a duplicate, and that question splits the item in front of the origin, between the two UTF-16
  // units of the emoji, so both halves become U+FFFD even though nothing is integrated.
  Doc doc(999, false);
  (void)doc.text("root");
  for (const std::string_view update : {"00018407011a04",
                                        "0203850700040104726f6f740174848507000b686520717569636b2062728485070b086f776e20666f782022"
                                      "840700040104726f6f74015a4684070005636f6c6f720522726564228684070005636f6c6f72046e756c6c85"
                                      "8407021d7b22766964656f223a22622e6d7034222c227769647468223a3332307d8684070304626f6c640474"
                                      "72756584840704017484840705016884840706016584840707032071758484070a01698484070b02636b8484"
                                      "070d0320627284840710086f776e20666f78208684071804626f6c64046e756c6cc48407028407030661f09f"
                                      "988062c684070b84070c05636f6c6f72052272656422c684071e84070c04626f6c64046e756c6cc484071f84"
                                      "070c0177c484072084070c026f72c484072284070c016cc484072384070c0164c684072484070c05636f6c6f"
                                      "72046e756c6cc684072584070c04626f6c640474727565c585070b85070c117b22666f726d756c61223a2278"
                                      "5e32227dc684070784070804626f6c64046e756c6cc684070a84070b04626f6c640474727565c68407058407"
                                      "0605636f6c6f72052272656422c684072a84070604626f6c64046e756c6cc484072b8407060661f09f988062"
                                      "c684072f84070605636f6c6f72046e756c6cc684073084070604626f6c640474727565c68407238407240563"
                                      "6f6c6f72046e756c6cc5840732840724117b22666f726d756c61223a22785e32227dc684073384072405636f"
                                      "6c6f72052272656422028507010001840704000307010e032102",
                                        "0147840700040104726f6f74015a4684070005636f6c6f720522726564228684070005636f6c6f72046e756c"
                                      "6c858407021d7b22766964656f223a22622e6d7034222c227769647468223a3332307d8684070304626f6c64"
                                      "047472756584840704017484840705016884840706016584840707032071758484070a01698484070b02636b"
                                      "8484070d0320627284840710026f7784840712026e208484071402666f848407160178848407170120868407"
                                      "1804626f6c64046e756c6cc48407028407030461efbfbdc484071b84070304efbfbd62c684070b84070c0563"
                                      "6f6c6f72052272656422c684071e84070c04626f6c64046e756c6cc484071f84070c0177c484072084070c02"
                                      "6f72c484072284070c016cc484072384070c0164c684072484070c05636f6c6f72046e756c6cc68407258407"
                                      "0c04626f6c640474727565c585070b85070c117b22666f726d756c61223a22785e32227dc684070784070804"
                                      "626f6c64046e756c6cc684070a84070b04626f6c640474727565c684070584070605636f6c6f720522726564"
                                      "22c684072a84070604626f6c64046e756c6cc484072b8407060461efbfbdc484072d84070603efbfbdc48407"
                                      "2e8407060162c684072f84070605636f6c6f72046e756c6cc684073084070604626f6c640474727565c68407"
                                      "2384072405636f6c6f72046e756c6cc5840732840724117b22666f726d756c61223a22785e32227dc6840733"
                                      "84072405636f6c6f72052272656422c6840714840715066974616c69630474727565c684073584071504626f"
                                      "6c64046e756c6cc48407368407150474686520c484073a84071508717569636b206272c4840742840715046f"
                                      "776e20c484074684071504666f7820c684074a840715066974616c6963046e756c6cc684074b84071504626f"
                                      "6c640474727565c684071d84070304626f6c640474727565c684074d84070305636f6c6f720622626c756522"
                                      "c484074e84070305776f726c64c684075384070304626f6c64046e756c6cc684075484070305636f6c6f7204"
                                      "6e756c6cc48507038507040178c484072d84072e04776f726cc484075a84072e0164c684071684071705636f"
                                      "6c6f72052272656422c684075c84071704626f6c64046e756c6cc684071784071805636f6c6f72046e756c6c"
                                      "c684075e84071804626f6c640474727565c684073a84073b066974616c6963046e756c6cc584076084073b1d"
                                      "7b22766964656f223a22622e6d7034222c227769647468223a3332307dc684076184073b066974616c696304"
                                      "74727565c484072d840757015ac6850700850701066974616c69630474727565c5840764850701117b22696d"
                                      "616765223a22612e706e67227dc6840765850701066974616c6963046e756c6c8685071305636f6c6f720522"
                                      "7265642284840767015a8684076805636f6c6f72046e756c6c0184070a0003040207010e0313021a0221022b"
                                      "0443045b05"}) {
    REQUIRE(doc.apply_update(unhex(update)).has_value());
  }

  CHECK_EQ(text_of(doc),
           "worldZworlbh quiwldckowthe quick brfox fox he xquick brown fox Z");
  CHECK_EQ(hex_of(doc.encode_state_as_update()),
           "0204850700040104726f6f74017484850700036865208485070308717569636b2062728485070b086f776e20"
           "666f782046840700040104726f6f74015a4684070005636f6c6f720522726564228684070005636f6c6f7204"
           "6e756c6c858407021d7b22766964656f223a22622e6d7034222c227769647468223a3332307d868407030462"
           "6f6c64047472756584840704017484840705016884840706016584840707032071758484070a01698484070b"
           "02636b8484070d0320627284840710026f7784840712026e208484071402666f848407160178848407170120"
           "8684071804626f6c64046e756c6cc48407028407030861efbfbdefbfbd62c684070b84070c05636f6c6f7205"
           "2272656422c684071e84070c04626f6c64046e756c6cc484071f84070c0177c484072084070c026f72c48407"
           "2284070c016cc484072384070c0164c684072484070c05636f6c6f72046e756c6cc684072584070c04626f6c"
           "640474727565c585070b85070c117b22666f726d756c61223a22785e32227dc684070784070804626f6c6404"
           "6e756c6cc684070a84070b04626f6c640474727565c684070584070605636f6c6f72052272656422c684072a"
           "84070604626f6c64046e756c6cc484072b8407060461efbfbdc484072d84070603efbfbdc484072e84070601"
           "62c684072f84070605636f6c6f72046e756c6cc684073084070604626f6c640474727565c684072384072405"
           "636f6c6f72046e756c6cc5840732840724117b22666f726d756c61223a22785e32227dc68407338407240563"
           "6f6c6f72052272656422c6840714840715066974616c69630474727565c684073584071504626f6c64046e75"
           "6c6cc48407368407150474686520c484073a84071508717569636b206272c4840742840715046f776e20c484"
           "074684071504666f7820c684074a840715066974616c6963046e756c6cc684074b84071504626f6c64047472"
           "7565c684071d84070304626f6c640474727565c684074d84070305636f6c6f720622626c756522c484074e84"
           "070305776f726c64c684075384070304626f6c64046e756c6cc684075484070305636f6c6f72046e756c6cc4"
           "8507038507040178c484072d84072e04776f726cc484075a84072e0164c684071684071705636f6c6f720522"
           "72656422c684075c84071704626f6c64046e756c6cc684071784071805636f6c6f72046e756c6cc684075e84"
           "071804626f6c640474727565c684073a84073b066974616c6963046e756c6cc584076084073b1d7b22766964"
           "656f223a22622e6d7034222c227769647468223a3332307dc684076184073b066974616c69630474727565c4"
           "84072d840757015ac6850700850701066974616c69630474727565c5840764850701117b22696d616765223a"
           "22612e706e67227dc6840765850701066974616c6963046e756c6c8685071305636f6c6f7205227265642284"
           "840767015a8684076805636f6c6f72046e756c6c02850701000184070a0003040207010e0313021a0421022b"
           "0443045b05");
}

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
  // full exchange - ycpp reproduces all four values byte for byte. Fixture sessions 17 and 19 land on
  // this same undefined edge: a peer that splits an item there keeps lone surrogates in memory, which
  // no replay can reach, so gen_text_sessions.mjs records what a replay of the update log produces.
  Doc writer(900, false);
  Doc editor(901, false);
  REQUIRE(writer.text("root").insert(0, "a😀b").has_value());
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
