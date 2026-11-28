// yjs/src/utils/Snapshot.js and yjs/tests/snapshot.tests.js: the JS snapshot tests are ported case
// by case, and the encodings, contents and snapshotContainsUpdate answers are compared against
// tests/fixtures/snapshot.json.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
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
#include "ycpp/snapshot.hpp"
#include "ycpp/text.hpp"
#include "ycpp/xml.hpp"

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

std::string string_field(const Any& value, std::string_view key) {
  return std::string(field(value, key).as_string());
}

std::size_t index_field(const Any& value, std::string_view key) {
  return static_cast<std::size_t>(field(value, key).as_integer());
}

void insert_all(ArrayRef array, std::size_t index, std::initializer_list<Any> values) {
  const std::vector<Any> copy(values);
  REQUIRE(array.insert(index, std::span<const Any>(copy.data(), copy.size())));
}

void must(std::expected<void, Error> result) {
  REQUIRE_MESSAGE(result.has_value(), "operation refused");
}

void must(bool done) {
  REQUIRE_MESSAGE(done, "operation refused");
}

// Every Any array read out of a fixture goes through the vector it holds.
const std::pmr::vector<Any>& items(const Any& value) {
  return value.as_array().items;
}

// The document the snapshot fixture builds: `client` matches the generator's clientID, so the
// structs and their ids are the same.
void apply_op(Doc& doc, const Any& op) {
  const std::string kind = string_field(op, "op");
  if (kind == "text.insert") {
    must(doc.text(string_field(op, "root"))
             .insert(index_field(op, "index"), string_field(op, "text")));
  } else if (kind == "text.delete") {
    doc.text(string_field(op, "root")).erase(index_field(op, "index"), index_field(op, "len"));
  } else if (kind == "text.format") {
    must(doc.text(string_field(op, "root"))
             .format(index_field(op, "index"), index_field(op, "len"),
                     field(op, "attributes").as_map()));
  } else if (kind == "array.insert") {
    const std::pmr::vector<Any>& values = field(op, "values").as_array().items;
    must(doc.array(string_field(op, "root"))
             .insert(index_field(op, "index"), std::span<const Any>(values.data(), values.size())));
  } else if (kind == "array.delete") {
    must(doc.array(string_field(op, "root"))
             .erase(index_field(op, "index"), index_field(op, "len")));
  } else if (kind == "map.set") {
    must(doc.map(string_field(op, "root")).set(string_field(op, "key"), field(op, "value")));
  } else if (kind == "map.delete") {
    must(doc.map(string_field(op, "root")).erase(string_field(op, "key")));
  } else if (kind != "snapshot" && kind != "update") {
    REQUIRE_MESSAGE(false, "unknown op " << kind);
  }
}

const Any* labeled(const Any& map_value, std::string_view label) {
  for (const auto& entry : map_value.as_map().entries) {
    if (entry.first == label) {
      return &entry.second;
    }
  }
  return nullptr;
}

// What a snapshot holds, in the shape the generator wrote.
void check_contents(const Snapshot& snapshot, const Any& expected) {
  const std::pmr::vector<Any>& sv = items(field(expected, "sv"));
  CHECK(snapshot.sv.size() == sv.size());
  for (const Any& entry : sv) {
    const std::pmr::vector<Any>& pair = items(entry);
    REQUIRE(pair.size() == 2);
    const auto client = static_cast<std::uint64_t>(pair[0].as_integer());
    CAPTURE(client);
    CHECK(snapshot.sv.get(client) == static_cast<std::uint32_t>(pair[1].as_integer()));
  }
  const std::pmr::vector<Any>& ds = items(field(expected, "ds"));
  std::size_t ranges = 0;
  for (const Any& entry : ds) {
    const std::pmr::vector<Any>& pair = items(entry);
    REQUIRE(pair.size() == 2);
    const auto client = static_cast<std::uint64_t>(pair[0].as_integer());
    const std::span<const DeleteRange> actual = snapshot.ds.ranges(client);
    const std::pmr::vector<Any>& expected_ranges = items(pair[1]);
    REQUIRE(actual.size() == expected_ranges.size());
    for (std::size_t index = 0; index < expected_ranges.size(); ++index) {
      const std::pmr::vector<Any>& range = items(expected_ranges[index]);
      REQUIRE(range.size() == 2);
      CHECK(actual[index].clock == static_cast<std::uint32_t>(range[0].as_integer()));
      CHECK(actual[index].len == static_cast<std::uint32_t>(range[1].as_integer()));
    }
    ranges += actual.size();
  }
  CHECK(snapshot.ds.range_count() == ranges);
}

Doc restore(const Doc& origin, const Snapshot& snapshot) {
  Doc restored(9000);
  const std::expected<void, Error> result = create_doc_from_snapshot(origin, snapshot, restored);
  REQUIRE_MESSAGE(result.has_value(), "create_doc_from_snapshot refused a valid snapshot");
  return restored;
}

}

TEST_CASE("snapshot: createDocFromSnapshot restores a text as it was") {
  Doc doc(1, /*gc=*/false);
  must(doc.text("").insert(0, "world!"));
  const Snapshot snapshot = doc.snapshot();
  must(doc.text("").insert(0, "hello "));
  Doc restored = restore(doc, snapshot);
  CHECK(restored.text("").to_string() == "world!");
  CHECK(doc.text("").to_string() == "hello world!");
}

TEST_CASE("snapshot: xml attributes are read as of the snapshot") {
  Doc doc(2, /*gc=*/false);
  XmlFragmentRef fragment = doc.map("").make_xml_fragment("el");
  std::optional<XmlElementRef> div = fragment.insert_element(0, "div");
  REQUIRE(div.has_value());
  const Snapshot snapshot1 = doc.snapshot();
  REQUIRE(div->set_attribute("a", Any{"1"}));
  const Snapshot snapshot2 = doc.snapshot();
  REQUIRE(div->set_attribute("a", Any{"2"}));
  CHECK(div->get_attribute("a").has_value());
  CHECK(div->to_string() == "<div a=\"2\"></div>");
  CHECK(restore(doc, snapshot1).map("").child_xml_fragment("el").to_string() == "<div></div>");
  CHECK(restore(doc, snapshot2).map("").child_xml_fragment("el").to_string() ==
        "<div a=\"1\"></div>");
}

TEST_CASE("snapshot: createDocFromSnapshot restores an array as it was") {
  Doc doc(3, /*gc=*/false);
  insert_all(doc.array("array"), 0, {Any{"hello"}});
  const Snapshot snapshot = doc.snapshot();
  insert_all(doc.array("array"), 1, {Any{"world"}});
  Doc restored = restore(doc, snapshot);
  CHECK(restored.array("array").to_json() == "[\"hello\"]");
  CHECK(doc.array("array").to_json() == "[\"hello\",\"world\"]");
}

TEST_CASE("snapshot: an empty snapshot restores an empty document") {
  Doc doc(4, /*gc=*/false);
  Snapshot snapshot = doc.snapshot();
  snapshot.sv.set(9999, 0);
  insert_all(doc.array(""), 0, {Any{"world"}});
  Doc restored = restore(doc, snapshot);
  CHECK(restored.array("").to_json() == "[]");
  CHECK(doc.array("").to_json() == "[\"world\"]");

  // A snapshot of the current state still restores that state.
  const Snapshot latest = doc.snapshot();
  Doc restored_latest = restore(doc, latest);
  CHECK(restored_latest.array("").to_json() == "[\"world\"]");
}

TEST_CASE("snapshot: a nested map comes back with the values it had") {
  Doc doc(5, /*gc=*/false);
  MapRef sub = doc.array("array").insert_map(0);
  REQUIRE(sub.set("key1", Any{"value1"}));
  const Snapshot snapshot = doc.snapshot();
  REQUIRE(sub.set("key2", Any{"value2"}));
  Doc restored = restore(doc, snapshot);
  CHECK(restored.array("array").to_json() == "[{\"key1\":\"value1\"}]");
  CHECK(doc.array("array").to_json() == "[{\"key1\":\"value1\",\"key2\":\"value2\"}]");
}

TEST_CASE("snapshot: a deleted item comes back") {
  Doc doc(6, /*gc=*/false);
  ArrayRef array = doc.array("array");
  insert_all(array, 0, {Any{"item1"}, Any{"item2"}});
  const Snapshot snapshot = doc.snapshot();
  REQUIRE(array.erase(0, 1));
  Doc restored = restore(doc, snapshot);
  CHECK(restored.array("array").to_json() == "[\"item1\",\"item2\"]");
  CHECK(doc.array("array").to_json() == "[\"item2\"]");
}

TEST_CASE("snapshot: an item whose left neighbour arrived later comes back in place") {
  Doc doc(7, /*gc=*/false);
  insert_all(doc.array("array"), 0, {Any{"item1"}});
  REQUIRE(doc.map("map").set("test", Any{std::int64_t{1}}));
  insert_all(doc.array("array"), 0, {Any{"item0"}});
  const Snapshot snapshot = doc.snapshot();
  REQUIRE(doc.array("array").erase(1, 1));
  Doc restored = restore(doc, snapshot);
  CHECK(restored.array("array").to_json() == "[\"item0\",\"item1\"]");
  CHECK(doc.array("array").to_json() == "[\"item0\"]");
}

TEST_CASE("snapshot: deleted items stay deleted in the restored document") {
  Doc doc(8, /*gc=*/false);
  insert_all(doc.array("array"), 0, {Any{"item1"}});
  REQUIRE(doc.array("array").erase(0, 1));
  const Snapshot snapshot = doc.snapshot();
  insert_all(doc.array("array"), 0, {Any{"item0"}});
  Doc restored = restore(doc, snapshot);
  CHECK(restored.array("array").to_json() == "[]");
  CHECK(doc.array("array").to_json() == "[\"item0\"]");
}

TEST_CASE("snapshot: a hole between two kept items is restored as a hole") {
  Doc doc(9, /*gc=*/false);
  ArrayRef array = doc.array("array");
  insert_all(array, 0, {Any{"item1"}, Any{"item2"}, Any{"item3"}});
  REQUIRE(array.erase(1, 1));
  const Snapshot snapshot = doc.snapshot();
  insert_all(array, 0, {Any{"item0"}});
  Doc restored = restore(doc, snapshot);
  CHECK(restored.array("array").to_json() == "[\"item1\",\"item3\"]");
  CHECK(doc.array("array").to_json() == "[\"item0\",\"item1\",\"item3\"]");
}

TEST_CASE("snapshot: two synced documents restore to the same state") {
  Doc first(10, /*gc=*/false);
  Doc second(11, /*gc=*/false);
  auto sync = [&first, &second] {
    REQUIRE(second.apply_update(first.encode_state_as_update(second.state_vector())).has_value());
    REQUIRE(first.apply_update(second.encode_state_as_update(first.state_vector())).has_value());
  };
  insert_all(first.array("array"), 0, {Any{"user1item1"}});
  sync();
  insert_all(second.array("array"), 1, {Any{"user2item1"}});
  sync();
  const Snapshot snapshot = first.snapshot();
  insert_all(first.array("array"), 2, {Any{"user1item2"}});
  sync();
  insert_all(second.array("array"), 3, {Any{"user2item2"}});
  sync();
  CHECK(restore(first, snapshot).array("array").to_json() == "[\"user1item1\",\"user2item1\"]");
  CHECK(restore(second, snapshot).array("array").to_json() == "[\"user1item1\",\"user2item1\"]");
}

TEST_CASE("snapshot: snapshotContainsUpdate answers the JS truth table") {
  Doc doc(12);
  std::vector<std::vector<byte>> updates;
  const Connection connection = doc.on_update(
      [](void* context, std::span<const byte> update) {
        auto& list = *static_cast<std::vector<std::vector<byte>>*>(context);
        list.emplace_back(update.begin(), update.end());
      },
      &updates);
  ArrayRef array = doc.array("");
  const Snapshot initial = doc.snapshot();
  insert_all(array, 0, {Any{std::int64_t{1}}});
  const Snapshot inserted = doc.snapshot();
  REQUIRE(array.erase(0, 1));
  const Snapshot final_state = doc.snapshot();
  REQUIRE(updates.size() == 2);
  CHECK_FALSE(snapshot_contains_update(initial, updates[0]));
  CHECK_FALSE(snapshot_contains_update(inserted, updates[1]));
  CHECK(snapshot_contains_update(inserted, updates[0]));
  CHECK(snapshot_contains_update(final_state, updates[0]));
  CHECK(snapshot_contains_update(final_state, updates[1]));
}

TEST_CASE("snapshot: an update that deletes more than the snapshot is not contained") {
  Doc local(13);
  must(local.text("t").insert(0, "abcdefghij"));
  local.text("t").erase(0, 3);
  Doc remote(14);
  REQUIRE(remote.apply_update(local.encode_state_as_update()).has_value());
  const Snapshot snapshot = remote.snapshot();
  local.text("t").erase(0, 3);
  CHECK_FALSE(snapshot_contains_update_v2(snapshot, local.encode_state_as_update_v2()));
}

TEST_CASE("snapshot: encodings match Yjs") {
  const std::expected<Any, Error> parsed =
      parse_json(read_fixture(TEST_FIXTURE_DIR "/snapshot.json"));
  REQUIRE(parsed.has_value());
  const std::pmr::vector<Any>& scenarios = items(field(*parsed, "scenarios"));
  REQUIRE(scenarios.size() == 3);
  for (const Any& scenario : scenarios) {
    CAPTURE(string_field(scenario, "name"));
    Doc doc(static_cast<std::uint64_t>(field(scenario, "client").as_integer()),
            field(scenario, "gc").as_bool());
    const Any& snapshots = field(scenario, "snapshots");
    const Any& updates = field(scenario, "updates");
    std::vector<Snapshot> taken;
    std::vector<std::string> labels;
    std::vector<std::vector<byte>> updates_v1;
    std::vector<std::vector<byte>> updates_v2;
    std::vector<std::string> update_labels;
    for (const Any& op : items(field(scenario, "ops"))) {
      const std::string kind = string_field(op, "op");
      if (kind == "snapshot") {
        const std::string label = string_field(op, "label");
        const Snapshot snapshot = doc.snapshot();
        const Any* expected = labeled(snapshots, label);
        REQUIRE(expected != nullptr);
        check_contents(snapshot, *expected);
        CHECK(hex_of(encode_snapshot(snapshot)) == string_field(*expected, "v1"));
        CHECK(hex_of(encode_snapshot_v2(snapshot)) == string_field(*expected, "v2"));
        taken.push_back(snapshot);
        labels.push_back(label);
      } else if (kind == "update") {
        const std::string label = string_field(op, "label");
        const Any* expected = labeled(updates, label);
        REQUIRE(expected != nullptr);
        CHECK(hex_of(doc.encode_state_as_update()) == string_field(*expected, "v1"));
        CHECK(hex_of(doc.encode_state_as_update_v2()) == string_field(*expected, "v2"));
        updates_v1.push_back(unhex(string_field(*expected, "v1")));
        updates_v2.push_back(unhex(string_field(*expected, "v2")));
        update_labels.push_back(label);
      } else {
        apply_op(doc, op);
      }
    }
    for (const Any& entry : items(field(scenario, "contains"))) {
      const std::pmr::vector<Any>& row = items(entry);
      REQUIRE(row.size() == 3);
      const std::string snapshot_label(row[0].as_string());
      const std::string update_label(row[1].as_string());
      const bool expected = row[2].as_bool();
      const auto snapshot_at = std::find(labels.begin(), labels.end(), snapshot_label);
      const auto update_at = std::find(update_labels.begin(), update_labels.end(), update_label);
      REQUIRE(snapshot_at != labels.end());
      REQUIRE(update_at != update_labels.end());
      const std::size_t snapshot_index = static_cast<std::size_t>(snapshot_at - labels.begin());
      const std::size_t update_index = static_cast<std::size_t>(update_at - update_labels.begin());
      CAPTURE(snapshot_label);
      CAPTURE(update_label);
      CHECK(snapshot_contains_update(taken[snapshot_index], updates_v1[update_index]) == expected);
      CHECK(snapshot_contains_update_v2(taken[snapshot_index], updates_v2[update_index]) ==
            expected);
    }
  }
}

TEST_CASE("snapshot: decoding untrusted bytes never crashes") {
  Doc doc(15, /*gc=*/false);
  must(doc.text("t").insert(0, "abc"));
  doc.text("t").erase(1, 1);
  const Snapshot snapshot = doc.snapshot();
  const std::vector<byte> encoded = encode_snapshot(snapshot);
  const std::vector<byte> encoded_v2 = encode_snapshot_v2(snapshot);

  SUBCASE("every truncation is refused or decodes to the same snapshot") {
    for (std::size_t length = 0; length < encoded.size(); ++length) {
      const std::expected<Snapshot, Error> result =
          decode_snapshot(std::span<const byte>(encoded.data(), length));
      if (result.has_value()) {
        CHECK(equal_snapshots(*result, snapshot));
      }
    }
    for (std::size_t length = 0; length < encoded_v2.size(); ++length) {
      const std::expected<Snapshot, Error> result =
          decode_snapshot_v2(std::span<const byte>(encoded_v2.data(), length));
      if (result.has_value()) {
        CHECK(equal_snapshots(*result, snapshot));
      }
    }
  }

  SUBCASE("a round trip is byte-identical") {
    const std::expected<Snapshot, Error> decoded = decode_snapshot(encoded);
    REQUIRE(decoded.has_value());
    CHECK(equal_snapshots(*decoded, snapshot));
    CHECK(hex_of(encode_snapshot(*decoded)) == hex_of(encoded));

    const std::expected<Snapshot, Error> decoded_v2 = decode_snapshot_v2(encoded_v2);
    REQUIRE(decoded_v2.has_value());
    CHECK(equal_snapshots(*decoded_v2, snapshot));
    CHECK(hex_of(encode_snapshot_v2(*decoded_v2)) == hex_of(encoded_v2));
  }

  SUBCASE("garbage is refused") {
    const std::vector<byte> garbage = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                       0xff, 0xff, 0xff, 0xff, 0xff, 0x01, 0x02, 0x03};
    CHECK_FALSE(decode_snapshot(garbage).has_value());
    CHECK_FALSE(decode_snapshot_v2(garbage).has_value());
  }

  SUBCASE("an unreadable count is refused, not allocated") {
    const std::vector<byte> huge = {0x80, 0x80, 0x80, 0x80, 0x10};
    CHECK_FALSE(decode_snapshot(huge).has_value());
    CHECK_FALSE(decode_snapshot_v2(huge).has_value());
  }
}

TEST_CASE("snapshot: an empty snapshot has nothing in it") {
  const Snapshot snapshot = empty_snapshot();
  CHECK(snapshot.ds.empty());
  CHECK(snapshot.sv.size() == 0);
  CHECK(equal_snapshots(snapshot, empty_snapshot()));
  Doc doc(16);
  must(doc.text("t").insert(0, "x"));
  CHECK_FALSE(equal_snapshots(snapshot, doc.snapshot()));
}

TEST_CASE("snapshot: isVisible follows the snapshot's clock and delete set") {
  Doc doc(17, /*gc=*/false);
  TextRef text = doc.text("t");
  must(text.insert(0, "abc"));
  const Snapshot snapshot = doc.snapshot();
  const std::optional<RelativePosition> at_start = text.sticky_index(0, 0);
  REQUIRE(at_start.has_value());
  REQUIRE(at_start->item.has_value());
  const Item* item = doc.item_at(*at_start->item);
  REQUIRE(item != nullptr);
  CHECK(is_visible(*item, nullptr));
  CHECK(is_visible(*item, &snapshot));

  text.erase(0, 1);
  CHECK_FALSE(is_visible(*item, nullptr));
  CHECK(is_visible(*item, &snapshot));

  Doc empty(18, /*gc=*/false);
  const Snapshot nothing = empty.snapshot();
  CHECK_FALSE(is_visible(*item, &nothing));
}

TEST_CASE("snapshot: createDocFromSnapshot refuses a garbage-collecting origin") {
  Doc doc(19, /*gc=*/true);
  must(doc.text("t").insert(0, "abc"));
  const Snapshot snapshot = doc.snapshot();
  Doc target(20);
  CHECK_FALSE(create_doc_from_snapshot(doc, snapshot, target).has_value());
}
