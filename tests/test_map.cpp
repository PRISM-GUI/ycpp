// Expected bytes, JSON and observer events come from tests/differential/gen_map.mjs, which runs the
// same operations through Yjs's YMap.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ycpp/encoding.hpp"
#include "ycpp/array.hpp"
#include "ycpp/map.hpp"
#include "ycpp/text.hpp"

using namespace ycpp;

namespace {

std::string read_text_file(std::string_view path) {
  std::FILE* file = std::fopen(std::string(path).c_str(), "rb");
  REQUIRE(file != nullptr);
  std::string text;
  char chunk[4096];
  while (const std::size_t read = std::fread(chunk, 1, sizeof(chunk), file)) {
    text.append(chunk, read);
  }
  std::fclose(file);
  return text;
}

std::vector<byte> decode_hex(std::string_view hex) {
  std::vector<byte> bytes;
  for (std::size_t index = 0; index + 1 < hex.size(); index += 2) {
    bytes.push_back(static_cast<byte>(std::stoul(std::string(hex.substr(index, 2)), nullptr, 16)));
  }
  return bytes;
}

std::string text_of(std::string_view hex) {
  const std::vector<byte> bytes = decode_hex(hex);
  return std::string(bytes.begin(), bytes.end());
}

std::string field(std::string_view line, std::string_view key) {
  const std::string pattern = std::string(key) + ":\"";
  const std::size_t at = line.find(pattern);
  if (at == std::string_view::npos) {
    return {};
  }
  std::string value;
  for (std::size_t index = at + pattern.size(); index < line.size(); ++index) {
    const char letter = line[index];
    if (letter == '\\' && index + 1 < line.size()) {
      value += line[++index];
      continue;
    }
    if (letter == '"') {
      break;
    }
    value += letter;
  }
  return value;
}

std::vector<std::vector<byte>> split_updates(std::string_view text) {
  std::vector<std::vector<byte>> updates;
  std::size_t position = 0;
  while (position <= text.size()) {
    const std::size_t end = text.find(',', position);
    const std::size_t stop = end == std::string_view::npos ? text.size() : end;
    if (stop > position) {
      updates.push_back(decode_hex(text.substr(position, stop - position)));
    }
    if (end == std::string_view::npos) {
      break;
    }
    position = end + 1;
  }
  return updates;
}

struct Case {
  std::string name;
  std::string json;
  std::string events;
  std::vector<byte> state;
  std::vector<byte> state_vector;
  std::vector<std::vector<byte>> updates;
  bool gc = true;
};

std::vector<Case> load_cases() {
  const std::string text = read_text_file(std::string(TEST_FIXTURE_DIR) + "/map.json");
  std::vector<Case> cases;
  std::size_t position = 0;
  while (position < text.size()) {
    const std::size_t end = text.find('\n', position);
    const std::size_t stop = end == std::string::npos ? text.size() : end;
    const std::string_view line(text.data() + position, stop - position);
    position = end == std::string::npos ? text.size() : end + 1;
    if (line.size() < 2 || line.front() != '{' || line.back() != '}') {
      continue;
    }
    Case test;
    test.name = field(line, "\"name\"");
    test.json = text_of(field(line, "\"json\""));
    test.events = field(line, "\"events\"");
    test.state = decode_hex(field(line, "\"state\""));
    test.state_vector = decode_hex(field(line, "\"state_vector\""));
    test.updates = split_updates(field(line, "\"updates\""));
    test.gc = line.find("\"gc\":false") == std::string_view::npos;
    cases.push_back(std::move(test));
  }
  return cases;
}

const Case& case_named(std::string_view name) {
  static const std::vector<Case> cases = load_cases();
  for (const Case& test : cases) {
    if (test.name == name) {
      return test;
    }
  }
  REQUIRE_MESSAGE(false, "no fixture named ", name);
  return cases.front();
}

std::vector<byte> encode_state_vector(const Doc& doc) {
  Encoder encoder;
  doc.state_vector().encode(encoder);
  return {encoder.bytes().begin(), encoder.bytes().end()};
}

const char* action_name(MapAction action) {
  switch (action) {
    case MapAction::added:
      return "add";
    case MapAction::updated:
      return "update";
    case MapAction::removed:
      return "delete";
  }
  return "";
}

// One transaction as `key:action[:oldValue]` entries joined by commas, transactions by slashes —
// the shape gen_map.mjs writes.
void record(void* context, std::span<const MapChange> changes) {
  auto& transactions = *static_cast<std::vector<std::string>*>(context);
  std::string text;
  for (const MapChange& change : changes) {
    if (!text.empty()) {
      text += ',';
    }
    text += std::string(change.key) + ':' + action_name(change.action);
    if (change.old_value.has_value()) {
      text += ':';
      text += to_json(*change.old_value);
    }
  }
  transactions.push_back(text);
}

std::string joined(const std::vector<std::string>& transactions) {
  std::string text;
  for (const std::string& transaction : transactions) {
    if (!text.empty()) {
      text += '/';
    }
    text += transaction;
  }
  return text;
}

void collect(void* context, std::string_view key, const Any& value) {
  auto& entries = *static_cast<std::vector<std::string>*>(context);
  entries.push_back(std::string(key) + '=' + to_json(value));
}

// A map value of `kind` written by `client`: Yjs never writes ContentJSON from a map any more, so
// these bytes are built by hand, like gen_updates.mjs does for its json fixture.
std::vector<byte> map_value_update(std::uint64_t client, std::uint8_t kind, std::string_view key,
                                   const std::function<void(Encoder&)>& write_payload) {
  Encoder encoder;
  encoder.write_var_uint(1);  // one client
  encoder.write_var_uint(1);  // one struct
  encoder.write_var_uint(client);
  encoder.write_var_uint(0);  // clock 0
  encoder.write_uint8(static_cast<std::uint8_t>(kind | 0x20));
  encoder.write_var_uint(1);  // parent is a root key
  encoder.write_var_string("root");
  encoder.write_var_string(key);
  write_payload(encoder);
  encoder.write_var_uint(0);  // empty delete set
  return {encoder.bytes().begin(), encoder.bytes().end()};
}

std::vector<byte> json_value_update() {
  return map_value_update(201, 2, "j", [](Encoder& encoder) {
    encoder.write_var_uint(1);
    encoder.write_var_string(R"({"a":[1,2]})");
  });
}

std::vector<byte> embed_value_update() {
  return map_value_update(202, 5, "e",
                          [](Encoder& encoder) { encoder.write_var_string(R"({"image":"x.png"})"); });
}

}

TEST_CASE("map operations encode and notify as yjs does") {
  const Case& test = case_named("local_ops");
  Doc doc(81, test.gc);
  MapRef map = doc.map("root");
  std::vector<std::string> transactions;
  const Connection connection = map.observe(record, &transactions);

  (void)map.set("a", Any{1});
  (void)map.set("b", Any{"two"});
  (void)map.set("a", Any{3});
  CHECK(map.erase("b"));

  CHECK_EQ(map.to_json(), test.json);
  CHECK_EQ(joined(transactions), test.events);
  CHECK_EQ(encode_state_vector(doc), test.state_vector);
  CHECK_EQ(doc.encode_state_as_update(), test.state);
  CHECK(connection.connected());

  const std::optional<Any> value = map.get("a");
  REQUIRE(value.has_value());
  CHECK(*value == Any{3});
}

TEST_CASE("nested maps render and encode as yjs does") {
  const Case& test = case_named("nested_map");
  Doc doc(82, test.gc);
  MapRef map = doc.map("root");
  std::vector<std::string> transactions;
  map.observe(record, &transactions);

  MapRef outer = map.map("outer");
  (void)outer.set("inner", Any{"value"});
  (void)map.set("n", Any{5});

  CHECK_EQ(map.to_json(), test.json);
  CHECK_EQ(outer.to_json(), "{\"inner\":\"value\"}");
  CHECK_EQ(joined(transactions), test.events);
  CHECK_EQ(encode_state_vector(doc), test.state_vector);
  CHECK_EQ(doc.encode_state_as_update(), test.state);

  // Yjs hands back the Y.Map itself; the closest thing here is its contents at that moment.
  const std::optional<Any> nested_value = map.get("outer");
  REQUIRE(nested_value.has_value());
  CHECK_EQ(to_json(*nested_value), "{\"inner\":\"value\"}");
}

TEST_CASE("concurrent map sets resolve as yjs does") {
  const Case& test = case_named("concurrent_set");
  Doc left(83, test.gc);
  Doc right(84, test.gc);
  (void)left.map("root").set("k", Any{"from-83"});
  (void)right.map("root").set("k", Any{"from-84"});

  REQUIRE_EQ(test.updates.size(), 2u);
  REQUIRE_EQ(left.encode_state_as_update(), test.updates[0]);
  REQUIRE_EQ(right.encode_state_as_update(), test.updates[1]);

  REQUIRE(left.apply_update(test.updates[1]).has_value());
  REQUIRE(right.apply_update(test.updates[0]).has_value());

  CHECK_EQ(left.map("root").to_json(), test.json);
  CHECK_EQ(right.map("root").to_json(), test.json);
  CHECK_EQ(left.encode_state_as_update(), test.state);
  CHECK_EQ(right.encode_state_as_update(), test.state);
  CHECK_EQ(encode_state_vector(left), test.state_vector);

  const std::optional<Any> winner = left.map("root").get("k");
  REQUIRE(winner.has_value());
  CHECK(*winner == Any{"from-84"});
}

TEST_CASE("remote map changes notify observers per transaction") {
  const Case& test = case_named("remote_events");
  Doc source(86, test.gc);
  Doc target(87, test.gc);
  std::vector<std::string> transactions;
  target.map("root").observe(record, &transactions);
  MapRef source_map = source.map("root");

  (void)source_map.set("a", Any{1});
  (void)source_map.set("b", Any{"two"});
  REQUIRE(target.apply_update(source.encode_state_as_update()).has_value());
  (void)source_map.set("a", Any{2});
  REQUIRE(target.apply_update(source.encode_state_as_update()).has_value());
  source_map.erase("b");
  REQUIRE(target.apply_update(source.encode_state_as_update()).has_value());

  CHECK_EQ(joined(transactions), test.events);
  CHECK_EQ(target.map("root").to_json(), test.json);
  CHECK_EQ(target.encode_state_as_update(), test.state);
  CHECK_EQ(encode_state_vector(target), test.state_vector);
}

TEST_CASE("a doc with gc off keeps deleted map content") {
  const Case& test = case_named("gc_off_delete");
  Doc doc(88, test.gc);
  MapRef map = doc.map("root");
  (void)map.set("a", Any{1});
  (void)map.set("b", Any{2});
  CHECK(map.erase("a"));

  CHECK_EQ(map.to_json(), test.json);
  CHECK_EQ(encode_state_vector(doc), test.state_vector);
  CHECK_EQ(doc.encode_state_as_update(), test.state);
}

TEST_CASE("a binary map value encodes as content binary") {
  const Case& test = case_named("binary_value");
  Doc doc(89, test.gc);
  MapRef map = doc.map("root");
  const std::vector<byte> bytes{1, 2, 255};
  (void)map.set("bytes", Any{Binary{std::pmr::vector<byte>(bytes.begin(), bytes.end())}});

  CHECK_EQ(encode_state_vector(doc), test.state_vector);
  CHECK_EQ(doc.encode_state_as_update(), test.state);
  CHECK_EQ(map.to_json(), test.json);

  const std::optional<Any> stored = map.get("bytes");
  REQUIRE(stored.has_value());
  CHECK_EQ(std::vector<byte>(stored->as_binary().begin(), stored->as_binary().end()), bytes);
  // JSON.stringify renders a Uint8Array as an object keyed by index.
  CHECK_EQ(to_json(*stored), R"({"0":1,"1":2,"2":255})");
}

TEST_CASE("map accessors read what was written") {
  Doc doc(42);
  MapRef map = doc.map("root");
  CHECK(!map.contains("x"));
  CHECK_EQ(map.size(), 0u);
  CHECK(!map.get("x").has_value());

  (void)map.set("x", Any{"one"});
  (void)map.set("y", Any{true});
  CHECK_EQ(map.size(), 2u);
  CHECK(map.contains("x"));

  std::vector<std::string> entries;
  map.for_each(collect, &entries);
  std::sort(entries.begin(), entries.end());
  REQUIRE_EQ(entries.size(), 2u);
  CHECK_EQ(entries[0], "x=\"one\"");
  CHECK_EQ(entries[1], "y=true");

  map.clear();
  CHECK_EQ(map.size(), 0u);
  CHECK_EQ(map.to_json(), "{}");
}

TEST_CASE("replacing or deleting a nested map reports the emptied map as the old value") {
  {
    const Case& test = case_named("nested_replace");
    Doc doc(91, test.gc);
    MapRef map = doc.map("root");
    std::vector<std::string> transactions;
    map.observe(record, &transactions);

    MapRef nested = map.map("m");
    (void)nested.set("inner", Any{1});
    (void)map.set("m", Any{"flat"});

    CHECK_EQ(joined(transactions), test.events);
    CHECK_EQ(map.to_json(), test.json);
    CHECK_EQ(encode_state_vector(doc), test.state_vector);
    CHECK_EQ(doc.encode_state_as_update(), test.state);
  }
  {
    const Case& test = case_named("nested_delete");
    Doc doc(92, test.gc);
    MapRef map = doc.map("root");
    std::vector<std::string> transactions;
    map.observe(record, &transactions);

    MapRef nested = map.map("m");
    (void)nested.set("inner", Any{1});
    CHECK(map.erase("m"));

    CHECK_EQ(joined(transactions), test.events);
    CHECK_EQ(map.to_json(), test.json);
    CHECK_EQ(encode_state_vector(doc), test.state_vector);
    CHECK_EQ(doc.encode_state_as_update(), test.state);
  }
}

TEST_CASE("json and embed values come back from a map") {
  Doc doc(44);
  MapRef map = doc.map("root");

  REQUIRE(doc.apply_update(json_value_update()).has_value());
  REQUIRE(doc.apply_update(embed_value_update()).has_value());

  const std::optional<Any> json = map.get("j");
  REQUIRE(json.has_value());
  CHECK_EQ(json->kind(), AnyKind::map);
  CHECK_EQ(to_json(*json), R"({"a":[1,2]})");

  const std::optional<Any> embed = map.get("e");
  REQUIRE(embed.has_value());
  CHECK_EQ(embed->kind(), AnyKind::map);
  CHECK_EQ(to_json(*embed), R"({"image":"x.png"})");

  CHECK_EQ(map.to_json(), R"({"e":{"image":"x.png"},"j":{"a":[1,2]}})");

  std::vector<std::string> entries;
  map.for_each(collect, &entries);
  std::sort(entries.begin(), entries.end());
  REQUIRE_EQ(entries.size(), 2u);
  CHECK_EQ(entries[0], "e={\"image\":\"x.png\"}");
  CHECK_EQ(entries[1], "j={\"a\":[1,2]}");
}

TEST_CASE("a disconnected map handle stays inert") {
  Doc doc(43);
  MapRef map = doc.map("root");
  (void)map.set("n", Any{1});
  CHECK(!map.map("n").connected());

  std::vector<std::string> transactions;
  Connection connection = map.observe(record, &transactions);
  connection.disconnect();
  CHECK(!connection.connected());
  (void)map.set("m", Any{2});
  CHECK(transactions.empty());
}

TEST_CASE("maps nested three deep render as yjs does") {
  const Case& test = case_named("deep_small");
  Doc doc(93, test.gc);
  MapRef map = doc.map("root");
  std::vector<std::string> transactions;
  map.observe(record, &transactions);

  MapRef outer = map.map("m");
  MapRef middle = outer.map("m");
  (void)middle.set("m", Any{1});

  CHECK_EQ(map.to_json(), test.json);
  CHECK_EQ(joined(transactions), test.events);
  CHECK_EQ(encode_state_vector(doc), test.state_vector);
  CHECK_EQ(doc.encode_state_as_update(), test.state);
}

struct SelfDisconnecting {
  Connection* connection = nullptr;
  std::vector<std::string>* log = nullptr;
};

void disconnect_self(void* context, std::span<const MapChange> changes) {
  SelfDisconnecting& state = *static_cast<SelfDisconnecting*>(context);
  record(state.log, changes);
  state.connection->disconnect();
}

TEST_CASE("an observer that disconnects itself is not called again") {
  Doc doc(45);
  MapRef map = doc.map("root");
  std::vector<std::string> log;
  Connection connection;
  SelfDisconnecting state{&connection, &log};
  connection = map.observe(disconnect_self, &state);

  (void)map.set("a", Any{1});
  (void)map.set("b", Any{2});

  REQUIRE_EQ(log.size(), 1u);
  CHECK_EQ(log.front(), "a:add");
  CHECK_EQ(map.to_json(), R"({"a":1,"b":2})");
}

struct AddingObserver {
  MapRef* map = nullptr;
  std::vector<std::string>* first = nullptr;
  std::vector<std::string>* late = nullptr;
  Connection* added = nullptr;
};

void add_late_observer(void* context, std::span<const MapChange> changes) {
  AddingObserver& state = *static_cast<AddingObserver*>(context);
  record(state.first, changes);
  if (!state.added->connected()) {
    *state.added = state.map->observe(record, state.late);
  }
}

TEST_CASE("an observer added during dispatch hears only later transactions") {
  Doc doc(46);
  MapRef map = doc.map("root");
  std::vector<std::string> first;
  std::vector<std::string> second;
  std::vector<std::string> late;
  Connection added;
  AddingObserver state{&map, &first, &late, &added};
  // anonymous: both must stay subscribed for the rest of the test
  [[maybe_unused]] Connection watcher = map.observe(add_late_observer, &state);
  [[maybe_unused]] Connection other = map.observe(record, &second);

  (void)map.set("a", Any{1});
  CHECK_EQ(joined(first), "a:add");
  CHECK_EQ(joined(second), "a:add");
  CHECK(late.empty());

  (void)map.set("b", Any{2});
  CHECK_EQ(joined(first), "a:add/b:add");
  CHECK_EQ(joined(second), "a:add/b:add");
  CHECK_EQ(joined(late), "b:add");
}

struct SelfRemoving {
  Connection* connection = nullptr;
  std::vector<std::string>* log = nullptr;
};

void remove_self(void* context, std::span<const MapChange> changes) {
  SelfRemoving& state = *static_cast<SelfRemoving*>(context);
  record(state.log, changes);
  state.connection->disconnect();
}

TEST_CASE("an observer that removes itself does not stop the ones after it") {
  Doc doc(50);
  MapRef map = doc.map("root");
  std::vector<std::string> before;
  std::vector<std::string> middle;
  std::vector<std::string> after;
  Connection middle_connection;
  SelfRemoving state{&middle_connection, &middle};
  map.observe(record, &before);
  middle_connection = map.observe(remove_self, &state);
  map.observe(record, &after);

  (void)map.set("a", Any{1});

  CHECK_EQ(joined(before), "a:add");
  CHECK_EQ(joined(middle), "a:add");
  CHECK_EQ(joined(after), "a:add");
}

struct EchoObserver {
  MapRef* map = nullptr;
  bool done = false;
};

void echo_once(void* context, std::span<const MapChange>) {
  EchoObserver& state = *static_cast<EchoObserver*>(context);
  if (state.done) {
    return;
  }
  state.done = true;
  (void)state.map->set("echo", Any{1});
}

TEST_CASE("a transaction opened by an observer runs after the current one") {
  Doc doc(47);
  MapRef map = doc.map("root");
  std::vector<std::string> log;
  EchoObserver echo{&map};
  map.observe(record, &log);
  map.observe(echo_once, &echo);

  std::size_t updates = 0;
  doc.on_update([](void* context, std::span<const byte>) {
    ++*static_cast<std::size_t*>(context);
  }, &updates);

  (void)map.set("a", Any{1});

  CHECK_EQ(joined(log), "a:add/echo:add");
  CHECK_EQ(map.to_json(), R"({"a":1,"echo":1})");
  CHECK_EQ(updates, 2u);
}

TEST_CASE("an update listener may apply an update while being notified") {
  Doc doc(49);
  doc.on_update([](void* context, std::span<const byte> update) {
    // The redelivery is a no-op; what the test watches is that it terminates.
    (void)static_cast<Doc*>(context)->apply_update(update);
  }, &doc);
  MapRef map = doc.map("root");
  (void)map.set("a", Any{1});
  CHECK_EQ(map.to_json(), R"({"a":1})");
}

TEST_CASE("a value nested too deeply is refused instead of poisoning the document") {
  Doc doc(97);
  MapRef map = doc.map("root");
  const auto nested = [](std::size_t depth) {
    Any value{std::int64_t{1}};
    for (std::size_t level = 0; level < depth; ++level) {
      AnyArray items;
      items.items.push_back(value);
      value = Any{std::move(items)};
    }
    return value;
  };
  // The deepest value the decoder accepts must still round-trip through an encoded state.
  const auto deepest = map.set("deep", nested(ycpp::max_any_depth));
  REQUIRE(deepest.has_value());
  Doc peer(98);
  REQUIRE(peer.apply_update(doc.encode_state_as_update()).has_value());
  CHECK_EQ(peer.to_json("root"), doc.to_json("root"));

  const auto too_deep = map.set("deeper", nested(ycpp::max_any_depth + 1));
  REQUIRE(!too_deep.has_value());
  CHECK_EQ(too_deep.error(), Error::too_deep);

  TextRef text = doc.text("body");
  const auto embed = text.insert_embed(0, nested(ycpp::max_any_depth + 1));
  REQUIRE(!embed.has_value());
  CHECK_EQ(embed.error(), Error::too_deep);
  AnyMap attributes;
  attributes.entries.emplace_back("deep", nested(ycpp::max_any_depth + 1));
  const auto formatted = text.format(0, 0, attributes);
  REQUIRE(!formatted.has_value());
  CHECK_EQ(formatted.error(), Error::too_deep);
  CHECK_EQ(doc.to_json("root"), peer.to_json("root"));
}

TEST_CASE("a handle only opens the nested type its key holds") {
  Doc doc(11);
  MapRef root = doc.map("root");
  TextRef text = root.text("k");
  REQUIRE(text.connected());
  REQUIRE(text.insert(0, "hi").has_value());

  // The same key is a text and nothing else: the other handles stay null and write nothing.
  CHECK(root.text("k").connected());
  CHECK_FALSE(root.map("k").connected());
  CHECK_FALSE(root.array("k").connected());
  REQUIRE(root.get("k").has_value());
  CHECK_EQ(root.get("k").value().as_string(), std::string_view("hi"));

  Doc peer(12, false);
  REQUIRE(peer.apply_update(doc.encode_state_as_update()).has_value());
  CHECK_EQ(peer.map("root").text("k").to_string(), std::string("hi"));
  CHECK_FALSE(peer.map("root").map("k").connected());
  CHECK_FALSE(peer.map("root").array("k").connected());
}

TEST_CASE("nested lookups reject a value or a nested type of another kind") {
  Doc doc(1);
  MapRef root = doc.map("root");
  REQUIRE(root.set("m", Any{1}).has_value());
  REQUIRE(root.map("nested").connected());
  REQUIRE(root.array("items").connected());
  REQUIRE(root.text("label").connected());

  CHECK(root.child("nested").has_value());
  CHECK_FALSE(root.child_array("nested").connected());
  CHECK_FALSE(root.child_text("nested").connected());

  CHECK(root.child_array("items").connected());
  CHECK_FALSE(root.child("items").has_value());
  CHECK_FALSE(root.child_text("items").connected());

  CHECK(root.child_text("label").connected());
  CHECK_FALSE(root.child("label").has_value());
  CHECK_FALSE(root.child_array("label").connected());

  CHECK_FALSE(root.child_array("m").connected());
  CHECK_FALSE(root.child_array("missing").connected());
  CHECK_FALSE(MapRef{}.child_text("label").connected());
}

TEST_CASE("a map's size counts the keys it currently holds, not the keys it ever held") {
  Doc doc(1);
  MapRef root = doc.map("root");
  CHECK_EQ(root.size(), 0u);

  REQUIRE(root.set("a", Any{1}).has_value());
  REQUIRE(root.set("b", Any{2}).has_value());
  CHECK_EQ(root.size(), 2u);

  REQUIRE(root.set("a", Any{3}).has_value());
  CHECK_EQ(root.size(), 2u);

  CHECK(root.erase("a"));
  CHECK_EQ(root.size(), 1u);
  CHECK_FALSE(root.erase("a"));
  CHECK_EQ(root.size(), 1u);

  REQUIRE(root.set("a", Any{4}).has_value());
  CHECK_EQ(root.size(), 2u);

  REQUIRE(root.set("nested", Any{5}).has_value());
  CHECK_EQ(root.size(), 3u);
  CHECK(root.erase("nested"));
  CHECK_EQ(root.size(), 2u);

  // A peer that never saw these writes rebuilds the same live count from the state itself.
  Doc replica(2);
  (void)replica.text("unused");
  REQUIRE(replica.apply_update(doc.encode_state_as_update()).has_value());
  CHECK_EQ(replica.map("root").size(), 2u);
  CHECK_EQ(replica.to_json("root"),
           R"({"a":4,"b":2})");

  // A deletion that arrives on its own takes the key back, and a second copy of it changes nothing.
  const std::vector<byte> state = doc.encode_state_as_update();
  Doc reader(3);
  (void)reader.text("unused");
  REQUIRE(reader.apply_update(state).has_value());
  REQUIRE(reader.apply_update(state).has_value());
  CHECK_EQ(reader.map("root").size(), 2u);

  Doc cleared(4);
  (void)cleared.text("unused");
  REQUIRE(cleared.apply_update(state).has_value());
  cleared.map("root").clear();
  CHECK_EQ(cleared.map("root").size(), 0u);
}
