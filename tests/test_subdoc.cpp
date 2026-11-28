// yjs/src/structs/ContentDoc.js and the subdocument parts of yjs/src/utils/Doc.js, with the subdoc
// cases of yjs tests/doc.tests.js. tests/differential/gen_subdoc.mjs produces the scripted sessions
// replayed at the end, byte for byte against Yjs.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/array.hpp"
#include "ycpp/content.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/item.hpp"
#include "ycpp/json.hpp"
#include "ycpp/map.hpp"
#include "ycpp/update.hpp"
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

std::string hex_of(std::span<const byte> bytes) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string text;
  for (const byte value : bytes) {
    text.push_back(digits[value >> 4]);
    text.push_back(digits[value & 0x0f]);
  }
  return text;
}

std::string hex_of(const std::vector<byte>& bytes) { return hex_of(std::span<const byte>(bytes)); }

const Any& field(const Any& value, std::string_view key) {
  for (const auto& [name, entry] : value.as_map().entries) {
    if (name == key) {
      return entry;
    }
  }
  REQUIRE_MESSAGE(false, "missing field " << key);
  static const Any empty;
  return empty;
}

bool has_field(const Any& value, std::string_view key) {
  for (const auto& [name, entry] : value.as_map().entries) {
    if (name == key) {
      return true;
    }
  }
  return false;
}

std::string string_field(const Any& value, std::string_view key) {
  const Any& entry = field(value, key);
  REQUIRE(entry.kind() == AnyKind::string);
  return std::string(entry.as_string());
}

std::size_t index_field(const Any& value, std::string_view key) {
  return static_cast<std::size_t>(field(value, key).as_integer());
}

bool bool_field(const Any& value, std::string_view key) {
  const Any& entry = field(value, key);
  REQUIRE(entry.kind() == AnyKind::boolean);
  return entry.as_bool();
}

std::vector<std::string> strings_of(const Any& value) {
  std::vector<std::string> strings;
  for (const Any& entry : value.as_array().items) {
    strings.emplace_back(entry.as_string());
  }
  return strings;
}

std::string join(const std::vector<std::string>& values) {
  std::string text;
  for (const std::string& value : values) {
    if (!text.empty()) {
      text.push_back(',');
    }
    text.append(value);
  }
  return text;
}

// The guid sets a 'subdocs' event carries, in the order each call reports them.
struct GuidSets {
  std::vector<std::string> added;
  std::vector<std::string> removed;
  std::vector<std::string> loaded;
};

struct SubdocLog {
  std::vector<GuidSets> events;
};

void on_subdocs(void* raw, const SubdocsEvent& event) {
  auto* log = static_cast<SubdocLog*>(raw);
  GuidSets sets;
  for (const auto& doc : event.added) {
    sets.added.emplace_back(doc->guid());
  }
  for (const auto& doc : event.removed) {
    sets.removed.emplace_back(doc->guid());
  }
  for (const auto& doc : event.loaded) {
    sets.loaded.emplace_back(doc->guid());
  }
  log->events.push_back(std::move(sets));
}

std::string guids_text(std::vector<std::string> guids) { return "[" + join(guids) + "]"; }

bool describes(const GuidSets& sets, const std::vector<std::string>& added,
               const std::vector<std::string>& removed, const std::vector<std::string>& loaded) {
  return sets.added == added && sets.removed == removed && sets.loaded == loaded;
}

// The op's name, safe to log: CAPTURE re-evaluates a failed expression, so a helper that asserts
// inside a logged expression would recurse into the reporter.
std::string op_name(const Any& op) {
  if (!has_field(op, "op")) {
    return {};
  }
  const Any& name = field(op, "op");
  return name.kind() == AnyKind::string ? std::string(name.as_string()) : std::string{};
}

std::shared_ptr<Doc> make_doc(std::string_view guid, bool auto_load = false) {
  static std::uint64_t next_client = 7000;
  auto doc = std::make_shared<Doc>(next_client++);
  doc->set_guid(guid);
  doc->set_auto_load(auto_load);
  return doc;
}

// Applies one op of the fixture to the document under test.
void apply_step(Doc& doc, const Any& op) {
  const std::string name = string_field(op, "op");
  if (name == "map_set" || name == "array_insert") {
    const std::string guid = string_field(op, "guid");
    const bool auto_load = has_field(op, "autoLoad") && bool_field(op, "autoLoad");
    std::shared_ptr<Doc> sub = make_doc(guid, auto_load);
    if (has_field(op, "shouldLoad") && !bool_field(op, "shouldLoad")) {
      sub->set_should_load(false);
    }
    if (has_field(op, "load") && bool_field(op, "load")) {
      sub->load();
    }
    if (name == "map_set") {
      REQUIRE(doc.map("mysubdocs").set_doc(string_field(op, "key"), sub));
    } else {
      REQUIRE(doc.array("myarray").insert_doc(index_field(op, "index"), sub));
    }
    return;
  }
  if (name == "map_load" || name == "array_load" || name == "map_destroy" ||
      name == "array_destroy") {
    std::shared_ptr<Doc> sub =
        name.rfind("map_", 0) == 0 ? doc.map("mysubdocs").child_doc(string_field(op, "key"))
                                   : doc.array("myarray").child_doc(index_field(op, "index"));
    REQUIRE(sub != nullptr);
    if (name == "map_load" || name == "array_load") {
      sub->load();
    } else {
      sub->destroy();
    }
    return;
  }
  if (name == "map_read" || name == "array_read") {
    return;
  }
  if (name == "map_delete") {
    doc.map("mysubdocs").erase(string_field(op, "key"));
    return;
  }
  FAIL("unknown subdoc op " << name);
}

// Rebuilds the document a fixture scenario started from, so the remote side can apply its update.
void apply_source(Doc& source, const Any& steps) {
  for (const Any& step : steps.as_array().items) {
    if (has_field(step, "op")) {
      apply_step(source, field(step, "op"));
    }
  }
}

std::string describe_subdoc(const std::shared_ptr<Doc>& sub) {
  return std::string(sub->guid()) + ":" + (sub->should_load() ? "1" : "0") + ":" +
         (sub->auto_load() ? "1" : "0");
}

std::string describe_entry(const Any& entry) {
  return string_field(entry, "guid") + ":" + (bool_field(entry, "shouldLoad") ? "1" : "0") + ":" +
         (bool_field(entry, "autoLoad") ? "1" : "0");
}

std::vector<std::string> described_subdocs(const Doc& doc) {
  std::vector<std::string> described;
  for (const std::shared_ptr<Doc>& sub : doc.get_subdocs()) {
    described.push_back(describe_subdoc(sub));
  }
  std::sort(described.begin(), described.end());
  return described;
}

std::vector<std::string> described_entries(const Any& slots, const Any& array) {
  std::vector<std::string> described;
  for (const Any& entry : slots.as_array().items) {
    described.push_back(describe_entry(entry));
  }
  for (const Any& entry : array.as_array().items) {
    described.push_back(describe_entry(entry));
  }
  std::sort(described.begin(), described.end());
  return described;
}

// The document the fixture read a position back as.
void check_target(const Any& step, const std::shared_ptr<Doc>& sub) {
  REQUIRE(sub != nullptr);
  const Any& target = field(step, "target");
  CHECK(sub->guid() == string_field(target, "guid"));
  CHECK(sub->should_load() == bool_field(target, "shouldLoad"));
  CHECK(sub->auto_load() == bool_field(target, "autoLoad"));
}

}

TEST_CASE("a subdocument is added, loaded and removed with its entry") {
  Doc doc(7101);
  doc.load();

  SubdocLog log;
  Connection connection = doc.observe_subdocs(&on_subdocs, &log);
  MapRef subdocs = doc.map("mysubdocs");
  REQUIRE(connection.connected());

  std::shared_ptr<Doc> a = make_doc("a");
  a->load();
  REQUIRE(subdocs.set_doc("a", a));
  REQUIRE(log.events.size() == 1);
  CHECK(describes(log.events[0], {"a"}, {}, {"a"}));

  REQUIRE(subdocs.child_doc("a") != nullptr);
  subdocs.child_doc("a")->load();
  CHECK(log.events.size() == 1);

  subdocs.child_doc("a")->destroy();
  REQUIRE(log.events.size() == 2);
  CHECK(describes(log.events[1], {"a"}, {"a"}, {}));

  subdocs.child_doc("a")->load();
  REQUIRE(log.events.size() == 3);
  CHECK(describes(log.events[2], {}, {}, {"a"}));

  std::shared_ptr<Doc> b = make_doc("a");
  b->set_should_load(false);
  REQUIRE(subdocs.set_doc("b", b));
  REQUIRE(log.events.size() == 4);
  CHECK(describes(log.events[3], {"a"}, {}, {}));

  subdocs.child_doc("b")->load();
  REQUIRE(log.events.size() == 5);
  CHECK(describes(log.events[4], {}, {}, {"a"}));

  std::shared_ptr<Doc> c = make_doc("c");
  c->load();
  REQUIRE(subdocs.set_doc("c", c));
  REQUIRE(log.events.size() == 6);
  CHECK(describes(log.events[5], {"c"}, {}, {"c"}));

  CHECK(join(doc.get_subdoc_guids()) == "a,c");
}

TEST_CASE("a remote document mirrors the subdocuments it receives") {
  Doc local(7102);
  MapRef local_subdocs = local.map("mysubdocs");
  std::shared_ptr<Doc> a = make_doc("a");
  a->load();
  REQUIRE(local_subdocs.set_doc("a", a));
  std::shared_ptr<Doc> b = make_doc("a");
  b->set_should_load(false);
  REQUIRE(local_subdocs.set_doc("b", b));
  std::shared_ptr<Doc> c = make_doc("c");
  c->load();
  REQUIRE(local_subdocs.set_doc("c", c));

  Doc remote(7103);
  SubdocLog log;
  remote.observe_subdocs(&on_subdocs, &log);
  CHECK(remote.get_subdocs().empty());
  REQUIRE(remote.apply_update(local.encode_state_as_update()).has_value());
  REQUIRE(log.events.size() == 1);
  CHECK(describes(log.events[0], {"a", "a", "c"}, {}, {}));

  MapRef remote_subdocs = remote.map("mysubdocs");
  REQUIRE(remote_subdocs.child_doc("a") != nullptr);
  remote_subdocs.child_doc("a")->load();
  REQUIRE(log.events.size() == 2);
  CHECK(describes(log.events[1], {}, {}, {"a"}));
  CHECK(join(remote.get_subdoc_guids()) == "a,c");

  remote_subdocs.erase("a");
  REQUIRE(log.events.size() == 3);
  CHECK(describes(log.events[2], {}, {"a"}, {}));
  CHECK(join(remote.get_subdoc_guids()) == "a,c");
}

TEST_CASE("a destroyed subdocument leaves a fresh entry and keeps loading") {
  Doc doc(7104);
  ArrayRef array = doc.array("myarray");
  std::shared_ptr<Doc> first = make_doc("one");
  SubdocLog log;
  doc.observe_subdocs(&on_subdocs, &log);
  REQUIRE(array.insert_doc(0, first));
  REQUIRE(log.events.size() == 1);
  CHECK(describes(log.events[0], {"one"}, {}, {"one"}));
  CHECK(first->should_load());
  CHECK(!first->auto_load());
  CHECK(log.events[0].loaded == std::vector<std::string>{"one"});

  first->destroy();
  std::shared_ptr<Doc> second = array.child_doc(0);
  REQUIRE(second != nullptr);
  CHECK(second != first);
  REQUIRE(log.events.size() == 2);
  CHECK(describes(log.events[1], {"one"}, {"one"}, {}));

  second->load();
  REQUIRE(log.events.size() == 3);
  CHECK(describes(log.events[2], {}, {}, {"one"}));
  CHECK(second->should_load());
}

TEST_CASE("an autoloading subdocument loads on its own") {
  Doc doc(7105);
  ArrayRef array = doc.array("myarray");
  std::shared_ptr<Doc> first = make_doc("auto", true);
  SubdocLog log;
  doc.observe_subdocs(&on_subdocs, &log);
  REQUIRE(array.insert_doc(0, first));
  CHECK(first->should_load());
  CHECK(first->auto_load());
  REQUIRE(log.events.size() == 1);
  CHECK(describes(log.events[0], {"auto"}, {}, {"auto"}));
}

TEST_CASE("a subdocument handle is destroyed with its parent entry") {
  auto parent = std::make_shared<Doc>(7106);
  MapRef subdocs = parent->map("mysubdocs");
  std::shared_ptr<Doc> child = make_doc("kept");
  REQUIRE(subdocs.set_doc("kept", child));
  CHECK(child->parent_item().has_value());

  subdocs.erase("kept");
  CHECK(subdocs.child_doc("kept") == nullptr);
  // Transaction.js destroys a removed subdoc, and the entry its parent item still holds is a fresh
  // document. The handle keeps working on its own, as a destroyed Doc does in Yjs.
  CHECK(child->is_destroyed());
  CHECK(child->guid() == "kept");
  CHECK(child->map("root").set("value", Any{std::int64_t{7}}));
  CHECK(parent->get_subdocs().empty());
}

TEST_CASE("a subdocument handle outlives its parent document") {
  std::shared_ptr<Doc> child = make_doc("survivor");
  {
    auto parent = std::make_shared<Doc>(7107);
    REQUIRE(parent->map("mysubdocs").set_doc("survivor", child));
    CHECK(child->parent_item().has_value());
  }
  CHECK(child->parent_item().has_value());
  CHECK(child->map("root").set("value", Any{std::int64_t{9}}).has_value());
  CHECK(child->map("root").get("value")->as_integer() == 9);
  CHECK(!child->is_destroyed());
}

TEST_CASE("subdoc fixture: Yjs events, guids and bytes") {
  const std::string text = read_fixture(std::string(TEST_FIXTURE_DIR) + "/subdoc.json");
  const auto parsed = parse_json(text);
  REQUIRE(parsed.has_value());

  const Any& scenarios = field(*parsed, "scenarios");
  for (const Any& scenario : scenarios.as_array().items) {
    if (!has_field(scenario, "steps")) {
      continue;
    }
    INFO(string_field(scenario, "name"));
    Doc doc(static_cast<std::uint64_t>(index_field(scenario, "client")));
    SubdocLog log;
    doc.observe_subdocs(&on_subdocs, &log);
    for (const Any& step : field(scenario, "steps").as_array().items) {
      if (!has_field(step, "op")) {
        continue;
      }
      const Any& op = field(step, "op");
      const std::string op_type = op_name(op);
      CAPTURE(op_type);
      log.events.clear();
      apply_step(doc, op);
      // The fixture records a step's event as null when the transaction reported none.
      if (has_field(step, "event") && field(step, "event").kind() == AnyKind::map) {
        const Any& event = field(step, "event");
        REQUIRE(log.events.size() == 1);
        CHECK(guids_text(log.events[0].added) ==
              "[" + join(strings_of(field(event, "added"))) + "]");
        CHECK(guids_text(log.events[0].removed) ==
              "[" + join(strings_of(field(event, "removed"))) + "]");
        CHECK(guids_text(log.events[0].loaded) ==
              "[" + join(strings_of(field(event, "loaded"))) + "]");
      } else {
        CHECK(log.events.empty());
      }
      if (has_field(step, "guids")) {
        CHECK(join(doc.get_subdoc_guids()) == join(strings_of(field(step, "guids"))));
      }
      if (has_field(step, "target")) {
        const std::shared_ptr<Doc> sub =
            op_type.rfind("map_", 0) == 0
                ? doc.map("mysubdocs").child_doc(string_field(op, "key"))
                : doc.array("myarray").child_doc(index_field(op, "index"));
        check_target(step, sub);
      }
      if (has_field(step, "v1")) {
        CHECK(hex_of(doc.encode_state_as_update()) == string_field(step, "v1"));
      }
      if (has_field(step, "v2")) {
        CHECK(hex_of(doc.encode_state_as_update_v2()) == string_field(step, "v2"));
      }
    }
  }
}

TEST_CASE("subdoc fixture: the remote side of the same sessions") {
  const std::string text = read_fixture(std::string(TEST_FIXTURE_DIR) + "/subdoc.json");
  const auto parsed = parse_json(text);
  REQUIRE(parsed.has_value());

  for (const Any& scenario : field(*parsed, "scenarios").as_array().items) {
    if (!has_field(scenario, "remote")) {
      continue;
    }
    INFO(string_field(scenario, "name"));
    Doc source(static_cast<std::uint64_t>(index_field(scenario, "client")));
    apply_source(source, field(scenario, "source"));
    REQUIRE(source.get_subdoc_guids().size() >= 2);

    Doc doc(static_cast<std::uint64_t>(index_field(scenario, "remoteClient")));
    SubdocLog log;
    doc.observe_subdocs(&on_subdocs, &log);
    for (const Any& step : field(scenario, "remote").as_array().items) {
      const std::string name = string_field(step, "op");
      CAPTURE(name);
      log.events.clear();
      const Any where = has_field(step, "where") ? field(step, "where") : Any{};
      if (name == "apply") {
        REQUIRE(doc.apply_update(source.encode_state_as_update()).has_value());
      } else if (name == "load") {
        const std::shared_ptr<Doc> sub =
            string_field(where, "root") == "map"
                ? doc.map("mysubdocs").child_doc(string_field(where, "key"))
                : doc.array("myarray").child_doc(index_field(where, "index"));
        REQUIRE(sub != nullptr);
        sub->load();
      } else if (name == "delete") {
        (void)doc.map("mysubdocs").erase(string_field(where, "key"));
      } else if (name != "subdocs") {
        FAIL("unknown remote op " << name);
      }
      if (has_field(step, "event")) {
        const Any& event = field(step, "event");
        REQUIRE(log.events.size() == 1);
        CHECK(guids_text(log.events[0].added) ==
              "[" + join(strings_of(field(event, "added"))) + "]");
        CHECK(guids_text(log.events[0].removed) ==
              "[" + join(strings_of(field(event, "removed"))) + "]");
        CHECK(guids_text(log.events[0].loaded) ==
              "[" + join(strings_of(field(event, "loaded"))) + "]");
      } else {
        CHECK(log.events.empty());
      }
      if (has_field(step, "guids")) {
        CHECK(join(doc.get_subdoc_guids()) == join(strings_of(field(step, "guids"))));
      }
      if (has_field(step, "subdocs")) {
        const std::vector<std::string> actual = described_subdocs(doc);
        const std::vector<std::string> expected = described_entries(
            field(step, "subdocs"),
            has_field(step, "array") ? field(step, "array") : Any{AnyArray{}});
        CAPTURE(join(actual));
        CAPTURE(join(expected));
        CHECK(actual == expected);
      }
      if (has_field(step, "v1")) {
        CHECK(hex_of(doc.encode_state_as_update()) == string_field(step, "v1"));
      }
      if (has_field(step, "v2")) {
        CHECK(hex_of(doc.encode_state_as_update_v2()) == string_field(step, "v2"));
      }
    }
  }
}

// A one-client update holding `count` subdoc structs under the root `root`, each with the given
// guid and opts. Hand-built because Yjs never writes shouldLoad on the wire (D1) and because the
// limits only show with more structs than a fixture would carry.
std::vector<byte> subdoc_update(std::uint64_t client, std::string_view root, std::string_view guid,
                                const Any& options, std::size_t count,
                                bool uuid_guids = false) {
  Encoder encoder;
  encoder.write_var_uint(1);
  encoder.write_var_uint(count);
  encoder.write_var_uint(client);
  encoder.write_var_uint(0);
  for (std::size_t index = 0; index < count; ++index) {
    encoder.write_uint8(static_cast<byte>(0x20 | 9));
    encoder.write_var_uint(1);
    encoder.write_var_string(root);
    encoder.write_var_string("k" + std::to_string(index));
    if (uuid_guids) {
      // A real 36-character guid, which is what makes a ContentDoc cost about 45 wire bytes.
      std::string unique(36, '0');
      const std::string digits = std::to_string(index);
      unique.replace(unique.size() - digits.size(), digits.size(), digits);
      encoder.write_var_string(unique);
    } else {
      encoder.write_var_string(guid);
    }
    encoder.write_any(options);
  }
  encoder.write_var_uint(0);
  return std::vector<byte>(encoder.bytes().begin(), encoder.bytes().end());
}

AnyMap options_with(std::string_view key, bool value) {
  AnyMap options;
  options.entries.emplace_back(std::pmr::string(key), Any{value});
  return options;
}

// Review of b38baf4, D1: shouldLoad from the wire must reach the subdocument, and autoLoad implies it.
TEST_CASE("a wire subdocument loads when its options ask it to") {
  Doc doc(7301);
  const std::vector<byte> update =
      subdoc_update(7301, "m", "flagged", Any{options_with("shouldLoad", true)}, 1);
  REQUIRE(doc.apply_update(update).has_value());
  const std::shared_ptr<Doc> flagged = doc.map("m").child_doc("k0");
  REQUIRE(flagged != nullptr);
  CHECK(flagged->should_load());
  CHECK_FALSE(flagged->auto_load());

  Doc autoloaded(7302);
  REQUIRE(autoloaded.apply_update(subdoc_update(7302, "m", "auto", Any{options_with("autoLoad", true)}, 1))
              .has_value());
  const std::shared_ptr<Doc> auto_doc = autoloaded.map("m").child_doc("k0");
  REQUIRE(auto_doc != nullptr);
  CHECK(auto_doc->should_load());
  CHECK(auto_doc->auto_load());
}

// Review of b38baf4, U1: the validating pass must not build a document per ContentDoc, and the
// delivering pass must not build more of them than a sane update carries. A ContentDoc with a uuid
// guid costs about 45 wire bytes, so the budget is one document per 32 bytes plus an allowance.
TEST_CASE("a wire update full of subdocuments is refused instead of allocating for each") {
  Doc small(7303);
  const std::vector<byte> two = subdoc_update(7303, "m", "small", Any{AnyMap{}}, 2);
  CHECK(small.apply_update(two).has_value());

  Doc many(7304);
  const std::vector<byte> overloaded = subdoc_update(7304, "m", "flood", Any{AnyMap{}}, 2000);
  const std::expected<void, Error> refused = many.apply_update(overloaded);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error() == Error::malformed);
  CHECK(many.map("m").size() == 0);
}

// Review of b38baf4, U1: two thousand real subdocuments in one update is a legitimate document, not
// a flood, and must be accepted rather than refused by an allowance that assumes a kilobyte each.
TEST_CASE("an update carrying two thousand uuid subdocuments applies") {
  Doc doc(7308);
  const std::vector<byte> update = subdoc_update(7308, "m", "", Any{AnyMap{}}, 2000, true);
  REQUIRE(update.size() > 90000);
  REQUIRE(doc.apply_update(update).has_value());
  CHECK(doc.map("m").size() == 2000);
}

// Review of b38baf4, U1: the structs a conversion or a merge reads never reach a document, so no
// subdocument may be built for them and no allowance may refuse a legitimate one.
TEST_CASE("converting and merging an update full of subdocuments builds no subdocument") {
  const std::vector<byte> update = subdoc_update(7310, "m", "flood", Any{AnyMap{}}, 2000);
  const std::expected<std::vector<byte>, Error> converted = convert_update_v1_to_v2(update);
  REQUIRE(converted.has_value());
  const std::expected<std::vector<byte>, Error> back = convert_update_v2_to_v1(*converted);
  REQUIRE(back.has_value());
  CHECK(*back == update);

  const std::span<const byte> parts[] = {*converted, *converted};
  const std::expected<std::vector<byte>, Error> merged = merge_updates_v2(parts);
  REQUIRE(merged.has_value());
  CHECK(*merged == *converted);
}

// Review of b38baf4, U2: a client id taken from the guid hash makes two subdocuments with one guid
// share an id. It must be derived from the document reading the update instead, with no process-wide
// state behind it.
TEST_CASE("two wire subdocuments with the same guid get different client ids") {
  const std::vector<byte> update = subdoc_update(7305, "m", "same-guid", Any{AnyMap{}}, 2);
  // Adding a subdocument hands it its parent's client id (Yjs: subdoc.clientID = doc.clientID), so the
  // id the wire source picks is read where it is picked, on the decode.
  const std::expected<DecodedUpdate, Error> decoded = decode_update(update);
  REQUIRE(decoded.has_value());
  const Item* first_item = decoded->store.item_at(ID{7305, 0});
  const Item* second_item = decoded->store.item_at(ID{7305, 1});
  REQUIRE(first_item != nullptr);
  REQUIRE(second_item != nullptr);
  const ContentDoc* first = as_doc(first_item->content);
  const ContentDoc* second = as_doc(second_item->content);
  REQUIRE(first != nullptr);
  REQUIRE(second != nullptr);
  REQUIRE(first->doc != nullptr);
  REQUIRE(second->doc != nullptr);
  CHECK(first->doc->client_id() != second->doc->client_id());
  CHECK(first->doc->guid() == "same-guid");
  CHECK(second->doc->guid() == "same-guid");

  Doc doc(7305);
  REQUIRE(doc.apply_update(update).has_value());
  CHECK(doc.map("m").size() == 2);
}

// Review of b38baf4, L4: storing a document inside itself, or an ancestor inside its own subtree,
// closes a shared_ptr cycle that never frees.
TEST_CASE("a document cannot be stored inside itself or its own subtree") {
  std::shared_ptr<Doc> parent = std::make_shared<Doc>(7306);
  std::shared_ptr<Doc> inner = std::make_shared<Doc>(7307);
  inner->set_guid("inner");
  REQUIRE(parent->map("m").set_doc("inner", inner));
  CHECK_FALSE(inner->map("m").set_doc("parent", parent));
  CHECK_FALSE(inner->map("m").set_doc("self", inner));
  CHECK_FALSE(parent->map("m").set_doc("self", parent));
  CHECK_FALSE(inner->map("m").contains("parent"));
  CHECK_FALSE(inner->map("m").contains("self"));
  CHECK_FALSE(parent->map("m").contains("self"));

  // An array entry refuses the same cycle.
  CHECK_FALSE(inner->array("list").insert_doc(0, parent));
}

// Review of b38baf4, D3: a subdocument added and deleted in one transaction is neither added nor
// removed, as ContentDoc.delete removes it from subdocsAdded.
TEST_CASE("a subdocument added and deleted in one transaction fires no event") {
  Doc parent(7308);
  SubdocLog log;
  const Connection connection = parent.observe_subdocs(&on_subdocs, &log);
  std::shared_ptr<Doc> doc = make_doc("transient");
  {
    Doc::TransactionGuard guard = parent.transact();
    REQUIRE(parent.map("m").set_doc("a", doc));
    REQUIRE(parent.map("m").erase("a"));
  }
  // ContentDoc.delete drops it from subdocsAdded, so nothing reports it as added or removed; it stays
  // in subdocsLoaded, which is the one thing Yjs still reports for it.
  for (const GuidSets& event : log.events) {
    CHECK(event.added.empty());
    CHECK(event.removed.empty());
  }
  CHECK(parent.get_subdocs().empty());
  CHECK(parent.map("m").size() == 0);
}

// Review of b38baf4, D4: a subdocument removed from the document is destroyed, as
// Transaction.js destroys subdocsRemoved after emitting the event, and that cascades.
TEST_CASE("a removed subdocument is destroyed with its own subtree") {
  Doc parent(7309);
  std::shared_ptr<Doc> doc = make_doc("doomed");
  std::shared_ptr<Doc> grandchild = make_doc("grandchild");
  REQUIRE(doc->map("m").set_doc("child", grandchild));
  REQUIRE(parent.map("m").set_doc("a", doc));
  CHECK_FALSE(doc->is_destroyed());
  REQUIRE(parent.map("m").erase("a"));
  CHECK(doc->is_destroyed());
  CHECK(grandchild->is_destroyed());
  CHECK(parent.get_subdocs().empty());
}

// Review of b38baf4, L5: moving a document keeps the observers of every kind and the subdocument
// state, instead of silently dropping most of it.
TEST_CASE("moving a document keeps its observers and subdocument state") {
  Doc doc(7310);
  doc.set_guid("moving");
  doc.set_auto_load(true);
  doc.set_should_load(true);
  doc.array("list").push_back(Any{std::int64_t{1}});
  std::shared_ptr<Doc> child = make_doc("kid");

  int updates = 0;
  int arrays = 0;
  int deeps = 0;
  int xmls = 0;
  int subdocs_seen = 0;
  const Connection on_update = doc.on_update(
      [](void* raw, std::span<const byte>) { ++*static_cast<int*>(raw); }, &updates);
  const Connection on_array = doc.array("list").observe(
      [](void* raw, std::span<const Any>) { ++*static_cast<int*>(raw); }, &arrays);
  const Connection on_deep = doc.array("list").observe_deep(
      [](void* raw, std::span<const Event>) { ++*static_cast<int*>(raw); }, &deeps);
  const Connection on_xml = doc.xml_fragment("frag").observe(
      [](void* raw, const XmlEvent&) { ++*static_cast<int*>(raw); }, &xmls);
  const Connection on_subdocs = doc.observe_subdocs(
      [](void* raw, const SubdocsEvent&) { ++*static_cast<int*>(raw); }, &subdocs_seen);
  REQUIRE(doc.map("m").set_doc("kid", child));

  Doc moved(std::move(doc));
  CHECK(moved.guid() == "moving");
  CHECK(moved.auto_load());
  CHECK(moved.should_load());
  CHECK_FALSE(moved.is_destroyed());
  REQUIRE(moved.get_subdocs().size() == 1);
  CHECK(join(moved.get_subdoc_guids()) == "kid");

  moved.array("list").push_back(Any{std::int64_t{2}});
  CHECK(updates == 2);
  CHECK(arrays == 1);
  CHECK(deeps == 1);
  moved.xml_fragment("frag").insert_element(0, "div");
  CHECK(xmls == 1);
  std::shared_ptr<Doc> another = make_doc("another");
  REQUIRE(moved.map("m").set_doc("another", another));
  CHECK(subdocs_seen == 2);
  CHECK(join(moved.get_subdoc_guids()) == "kid,another");
}
