// yjs/src/utils/RelativePosition.js and yjs/tests/relativePositions.tests.js: the positional tests are
// ported case by case, the binary and JSON forms are compared against
// tests/fixtures/relative_positions.json, and hostile bytes must be refused without a crash.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdint>
#include <cstdio>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/array.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/json.hpp"
#include "ycpp/map.hpp"
#include "ycpp/relative_position.hpp"
#include "ycpp/text.hpp"

using namespace ycpp;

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

std::string hex_of(std::span<const byte> bytes) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string text;
  for (const byte value : bytes) {
    text.push_back(digits[value >> 4]);
    text.push_back(digits[value & 0x0f]);
  }
  return text;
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

std::size_t index_field(const Any& value, std::string_view key) {
  return static_cast<std::size_t>(field(value, key).as_integer());
}

std::string string_field(const Any& value, std::string_view key) {
  return std::string(field(value, key).as_string());
}

// The type a fixture op or position names: a root type by name, or a nested one under a map key.
TextRef fixture_text(Doc& doc, const Any& target) {
  if (target.kind() != AnyKind::map) {
    return doc.text(std::string(target.as_string()));
  }
  return doc.map(string_field(target, "root")).text(string_field(target, "key"));
}

ArrayRef fixture_array(Doc& doc, const Any& target) {
  if (target.kind() != AnyKind::map) {
    return doc.array(std::string(target.as_string()));
  }
  return doc.map(string_field(target, "root")).array(string_field(target, "key"));
}

std::vector<Any> script_values(const Any& op) {
  std::vector<Any> values;
  for (const Any& value : field(op, "values").as_array().items) {
    values.push_back(value);
  }
  return values;
}

// checkRelativePositions from yjs/tests/relativePositions.tests.js: every visible position, in all
// three associations, survives a binary round trip and resolves back to itself.
void check_positions(Doc& doc, TextRef& text) {
  for (std::size_t index = 0; index < text.length(); ++index) {
    for (const std::int32_t assoc : {-1, 0, 1}) {
      const std::optional<RelativePosition> position = text.sticky_index(index, assoc);
      REQUIRE(position.has_value());
      const std::vector<byte> bytes = encode_relative_position(*position);
      CHECK_FALSE(bytes.empty());
      const std::optional<RelativePosition> decoded = decode_relative_position(bytes);
      REQUIRE(decoded.has_value());
      // The wire form does not carry a root name when it carries an item, so the decoded position
      // is structurally smaller; re-encoding it must give the same bytes.
      CHECK(encode_relative_position(*decoded) == bytes);
      const std::optional<AbsolutePosition> absolute = doc.absolute_position(*decoded);
      REQUIRE(absolute.has_value());
      CHECK_EQ(absolute->index, index);
      CHECK_EQ(absolute->assoc, assoc);
    }
  }
}

void apply(const std::string& name, Doc& target, Doc& source) {
  CAPTURE(name);
  REQUIRE(target.apply_update(source.encode_state_as_update(target.state_vector())).has_value());
}

}  // namespace

// tests/differential/gen_relative_positions.mjs: Yjs's bytes and JSON for every position of six
// scripted documents.
TEST_CASE("yjs relative positions encode, decode and resolve identically") {
  const std::string text =
      read_fixture(std::string(TEST_FIXTURE_DIR) + "/relative_positions.json");
  const auto parsed = parse_json(text);
  REQUIRE(parsed.has_value());

  std::size_t positions = 0;
  for (const Any& entry : field(*parsed, "scenarios").as_array().items) {
    CAPTURE(std::string(field(entry, "name").as_string()));
    const bool gc = field(entry, "gc").as_bool();
    Doc doc(static_cast<std::uint64_t>(field(entry, "client").as_integer()), gc);
    for (const Any& op : field(entry, "ops").as_array().items) {
      const std::string kind = string_field(op, "kind");
      const std::size_t index = index_field(op, "index");
      if (kind == "text") {
        REQUIRE(fixture_text(doc, field(op, "target"))
                    .insert(index, string_field(op, "text"))
                    .has_value());
      } else {
        REQUIRE(fixture_array(doc, field(op, "target")).insert(index, script_values(op)));
      }
    }

    for (const Any& expected : field(entry, "positions").as_array().items) {
      CAPTURE(index_field(expected, "index"));
      const std::string kind = string_field(expected, "kind");
      const std::size_t index = index_field(expected, "index");
      const std::int32_t assoc = static_cast<std::int32_t>(field(expected, "assoc").as_integer());
      std::optional<RelativePosition> position;
      if (kind == "text") {
        TextRef type = fixture_text(doc, field(expected, "target"));
        position = type.sticky_index(index, assoc);
      } else {
        ArrayRef type = fixture_array(doc, field(expected, "target"));
        position = type.sticky_index(index, assoc);
      }
      REQUIRE(position.has_value());

      const std::vector<byte> bytes = encode_relative_position(*position);
      CHECK_EQ(hex_of(bytes), string_field(expected, "bytes"));
      CHECK_EQ(to_json(*parse_json(relative_position_to_json(*position))),
               to_json(field(expected, "json")));

      const std::vector<byte> reference = unhex(string_field(expected, "bytes"));
      const std::optional<RelativePosition> decoded = decode_relative_position(reference);
      REQUIRE(decoded.has_value());
      CHECK(encode_relative_position(*decoded) == reference);

      const std::optional<RelativePosition> from_json =
          relative_position_from_json(to_json(field(expected, "json")));
      REQUIRE(from_json.has_value());
      CHECK(*from_json == *position);
      ++positions;
    }
  }
  CHECK_EQ(positions, 61u);
}

TEST_CASE("relative positions resolve back to the index that made them") {
  // Case 1: repeated inserts at the front split the first item.
  {
    Doc doc(1);
    TextRef text = doc.text("t");
    REQUIRE(text.insert(0, "1").has_value());
    REQUIRE(text.insert(0, "abc").has_value());
    REQUIRE(text.insert(0, "z").has_value());
    REQUIRE(text.insert(0, "y").has_value());
    REQUIRE(text.insert(0, "x").has_value());
    check_positions(doc, text);
  }
  // Case 2 and case 3: plain inserts.
  {
    Doc doc(1);
    TextRef text = doc.text("t");
    REQUIRE(text.insert(0, "abc").has_value());
    check_positions(doc, text);
    REQUIRE(text.insert(0, "1").has_value());
    REQUIRE(text.insert(0, "xyz").has_value());
    check_positions(doc, text);
  }
  // Case 5: the item that holds a position may be moved behind a later insert.
  {
    Doc doc(1);
    TextRef text = doc.text("t");
    REQUIRE(text.insert(0, "2").has_value());
    REQUIRE(text.insert(0, "1").has_value());
    check_positions(doc, text);
  }
  // Case 6: an empty text resolves to its start, named by the root.
  {
    Doc doc(1);
    TextRef text = doc.text("t");
    const std::optional<RelativePosition> position = text.sticky_index(0, -1);
    REQUIRE(position.has_value());
    CHECK_FALSE(position->item.has_value());
    CHECK_FALSE(position->type.has_value());
    REQUIRE(position->tname.has_value());
    CHECK_EQ(std::string(*position->tname), std::string("t"));
    const std::optional<AbsolutePosition> absolute = doc.absolute_position(*position);
    REQUIRE(absolute.has_value());
    CHECK_EQ(absolute->index, 0u);
    CHECK_EQ(absolute->assoc, -1);
  }
}

TEST_CASE("a position follows an edit before it and stays put after it") {
  // Case 7 of yjs/tests/relativePositions.tests.js, with an edit in between.
  Doc doc(1);
  TextRef text = doc.text("t");
  REQUIRE(text.insert(0, "abcde").has_value());
  const std::optional<RelativePosition> position = text.sticky_index(2, 0);
  REQUIRE(position.has_value());
  const std::optional<AbsolutePosition> before = doc.absolute_position(*position);
  REQUIRE(before.has_value());
  CHECK_EQ(before->index, 2u);
  // followUndone=false must agree when nothing was undone (the undo manager is task 7).
  const std::optional<AbsolutePosition> unfollowed = doc.absolute_position(*position, false);
  REQUIRE(unfollowed.has_value());
  CHECK_EQ(unfollowed->index, 2u);

  REQUIRE(text.insert(0, "XY").has_value());
  const std::optional<AbsolutePosition> after = doc.absolute_position(*position);
  REQUIRE(after.has_value());
  CHECK_EQ(after->index, 4u);
}

TEST_CASE("association decides which side of the insertion point a position keeps") {
  // testRelativePositionAssociationDifference: insert '10' by two front inserts, then 'x' in the
  // middle. The association-0 position ends up after the insert, the association-(-1) one before it.
  Doc doc(1);
  TextRef text = doc.text("t");
  REQUIRE(text.insert(0, "2").has_value());
  REQUIRE(text.insert(0, "1").has_value());
  const std::optional<RelativePosition> after_position = text.sticky_index(1, 0);
  const std::optional<RelativePosition> before_position = text.sticky_index(1, -1);
  REQUIRE(after_position.has_value());
  REQUIRE(before_position.has_value());
  REQUIRE(text.insert(1, "x").has_value());
  const std::optional<AbsolutePosition> after = doc.absolute_position(*after_position);
  const std::optional<AbsolutePosition> before = doc.absolute_position(*before_position);
  REQUIRE(after.has_value());
  REQUIRE(before.has_value());
  CHECK_EQ(after->index, 2u);
  CHECK_EQ(before->index, 1u);
}

TEST_CASE("a position from one peer follows an update applied on another") {
  Doc local(1);
  Doc remote(2);
  TextRef text = local.text("t");
  REQUIRE(text.insert(0, "abcde").has_value());
  const std::optional<RelativePosition> position = text.sticky_index(4, 0);
  REQUIRE(position.has_value());
  apply("local to remote", remote, local);
  REQUIRE(remote.text("t").insert(0, "XY").has_value());
  apply("remote to local", local, remote);
  CHECK_EQ(text.to_string(), "XYabcde");
  const std::optional<AbsolutePosition> absolute = local.absolute_position(*position);
  REQUIRE(absolute.has_value());
  CHECK_EQ(absolute->index, 6u);
}

TEST_CASE("two positions that name the same place compare equal") {
  Doc doc(1);
  TextRef text = doc.text("t");
  REQUIRE(text.insert(0, "abc").has_value());
  const std::optional<RelativePosition> first = text.sticky_index(1, 0);
  const std::optional<RelativePosition> second = text.sticky_index(1, 0);
  const std::optional<RelativePosition> third = text.sticky_index(1, -1);
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  REQUIRE(third.has_value());
  CHECK(*first == *second);
  CHECK_FALSE(*first == *third);
}

TEST_CASE("hostile relative position bytes and JSON are refused, never crash") {
  for (const std::vector<byte>& bytes : std::vector<std::vector<byte>>{
           {}, {0}, {0, 1}, {1}, {1, 2, static_cast<byte>('a')}, {2}, {3}, {0xff}, {0xff, 0xff, 0xff, 0xff},
           {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f}}) {
    const std::optional<RelativePosition> decoded = decode_relative_position(bytes);
    if (decoded.has_value()) {
      (void)encode_relative_position(*decoded);
    }
  }
  // Deterministic pseudo-random bytes: the decoder must terminate and either refuse them or hand
  // back a position its own encoder accepts.
  std::uint32_t state = 12345;
  std::vector<byte> bytes;
  for (int round = 0; round < 2000; ++round) {
    state = state * 1664525u + 1013904223u;
    bytes.resize(state % 33u);
    for (byte& value : bytes) {
      state = state * 1664525u + 1013904223u;
      value = static_cast<byte>(state >> 24);
    }
    const std::optional<RelativePosition> decoded = decode_relative_position(bytes);
    if (decoded.has_value()) {
      (void)encode_relative_position(*decoded);
    }
  }

  for (const std::string_view json : {"", "null", "[]", "{}", "{\"item\":{}}",
                                      "{\"item\":{\"client\":1}}", "{\"type\":{\"clock\":1}}",
                                      "{\"tname\":5}"}) {
    const std::optional<RelativePosition> decoded = relative_position_from_json(json);
    if (decoded.has_value()) {
      (void)encode_relative_position(*decoded);
    }
  }
}
