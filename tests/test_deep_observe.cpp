// yjs/src/utils/YEvent.js and the observeDeep path of yjs/src/types/AbstractType.js: every deep
// observer receives the events under its type, with Yjs's paths, key changes and deltas, in Yjs's
// order. tests/differential/gen_deep.mjs produces the scripted sessions replayed here.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/array.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/json.hpp"
#include "ycpp/map.hpp"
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

bool has_field(const Any& value, std::string_view key) {
  for (const auto& entry : value.as_map().entries) {
    if (entry.first == key) {
      return true;
    }
  }
  return false;
}

std::size_t index_field(const Any& value, std::string_view key) {
  return static_cast<std::size_t>(field(value, key).as_integer());
}

std::string string_field(const Any& value, std::string_view key) {
  return std::string(field(value, key).as_string());
}

// One call an observer received: the label it was registered under, the transaction origin, and the
// events as JSON in the fixture's shape.
struct Call {
  std::string observer;
  std::string origin;
  std::vector<std::string> events;
};

struct Log {
  std::vector<Call> calls;
};

struct ObserverContext {
  Log* log = nullptr;
  Doc* doc = nullptr;
  std::string label;
};

const char* kind_name(EventKind kind) {
  switch (kind) {
    case EventKind::map:
      return "map";
    case EventKind::array:
      return "array";
    case EventKind::text:
      return "text";
  }
  return "map";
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
  return "add";
}

std::string path_json(std::span<const PathStep> path) {
  std::string out = "[";
  bool first = true;
  for (const PathStep& step : path) {
    if (!first) {
      out += ',';
    }
    first = false;
    if (const auto* key = std::get_if<std::pmr::string>(&step)) {
      out += to_json_string(*key);
    } else {
      out += std::to_string(std::get<std::size_t>(step));
    }
  }
  out += ']';
  return out;
}

std::string change_json(const MapChange& change) {
  std::string out = "{\"action\":\"";
  out += action_name(change.action);
  out += '"';
  if (change.old_value.has_value()) {
    out += ",\"oldValue\":";
    out += to_json(*change.old_value);
  }
  out += '}';
  return out;
}

std::string keys_json(std::span<const MapChange> changes) {
  std::string out = "{";
  bool first = true;
  for (const MapChange& change : changes) {
    if (!first) {
      out += ',';
    }
    first = false;
    out += to_json_string(change.key);
    out += ':';
    out += change_json(change);
  }
  out += '}';
  return out;
}

std::string delta_json(std::span<const Any> delta) {
  AnyArray ops{std::pmr::vector<Any>{delta.begin(), delta.end()}};
  return to_json(Any{std::move(ops)});
}

std::string event_json(const Event& event) {
  std::string out = "{\"target\":\"";
  out += kind_name(event.target_kind());
  out += "\",\"path\":";
  out += path_json(event.path());
  if (event.target_kind() == EventKind::map) {
    out += ",\"keys\":";
    out += keys_json(event.keys());
  } else {
    out += ",\"delta\":";
    out += delta_json(event.delta());
  }
  out += '}';
  return out;
}

void record(ObserverContext& context, std::vector<std::string> events) {
  context.log->calls.push_back(Call{context.label, to_json(context.doc->origin()), std::move(events)});
}

void deep_callback(void* raw, std::span<const Event> events) {
  auto& context = *static_cast<ObserverContext*>(raw);
  std::vector<std::string> recorded;
  recorded.reserve(events.size());
  for (const Event& event : events) {
    recorded.push_back(event_json(event));
  }
  record(context, std::move(recorded));
}

void map_callback(void* raw, std::span<const MapChange> changes) {
  auto& context = *static_cast<ObserverContext*>(raw);
  record(context, {std::string("{\"target\":\"map\",\"path\":[],\"keys\":") + keys_json(changes) + "}"});
}

void array_callback(void* raw, std::span<const Any> delta) {
  auto& context = *static_cast<ObserverContext*>(raw);
  record(context, {std::string("{\"target\":\"array\",\"path\":[],\"delta\":") + delta_json(delta) +
                   "}"});
}

void text_callback(void* raw, std::span<const Any> delta) {
  auto& context = *static_cast<ObserverContext*>(raw);
  record(context, {std::string("{\"target\":\"text\",\"path\":[],\"delta\":") + delta_json(delta) +
                   "}"});
}

std::string root_of(const Any& target) { return string_field(target, "root"); }

MapRef script_map(Doc& doc, const Any& target) {
  if (target.kind() != AnyKind::map) {
    return doc.map(std::string(target.as_string()));
  }
  if (has_field(target, "key")) {
    return doc.map(root_of(target)).map(string_field(target, "key"));
  }
  return doc.array(root_of(target)).child_map(index_field(target, "index"));
}

ArrayRef script_array(Doc& doc, const Any& target) {
  if (target.kind() != AnyKind::map) {
    return doc.array(std::string(target.as_string()));
  }
  if (has_field(target, "key")) {
    return doc.map(root_of(target)).array(string_field(target, "key"));
  }
  return doc.array(root_of(target)).child_array(index_field(target, "index"));
}

TextRef script_text(Doc& doc, const Any& target) {
  if (target.kind() != AnyKind::map) {
    return doc.text(std::string(target.as_string()));
  }
  if (has_field(target, "key")) {
    return doc.map(root_of(target)).text(string_field(target, "key"));
  }
  return doc.array(root_of(target)).child_text(index_field(target, "index"));
}

std::vector<Any> script_values(const Any& op) {
  std::vector<Any> values;
  for (const Any& value : field(op, "values").as_array().items) {
    values.push_back(value);
  }
  return values;
}

struct Observers {
  std::vector<std::unique_ptr<ObserverContext>> contexts;
  std::vector<Connection> connections;

  void add(Log& log, Doc& doc, const Any& op) {
    contexts.push_back(std::make_unique<ObserverContext>(
        ObserverContext{&log, &doc, string_field(op, "label")}));
    ObserverContext* context = contexts.back().get();
    const std::string kind = string_field(op, "kind");
    const Any& target = field(op, "target");
    const bool deep = field(op, "deep").as_bool();
    Connection connection;
    if (kind == "map") {
      MapRef map = script_map(doc, target);
      REQUIRE(map.connected());
      connection = deep ? map.observe_deep(deep_callback, context) : map.observe(map_callback, context);
    } else if (kind == "array") {
      ArrayRef array = script_array(doc, target);
      REQUIRE(array.connected());
      connection = deep ? array.observe_deep(deep_callback, context)
                        : array.observe(array_callback, context);
    } else {
      TextRef text = script_text(doc, target);
      REQUIRE(text.connected());
      connection = deep ? text.observe_deep(deep_callback, context)
                        : text.observe(text_callback, context);
    }
    REQUIRE(connection.connected());
    connections.push_back(std::move(connection));
  }
};

void create_nested(Doc& doc, const Any& target, std::string_view key, std::string_view kind) {
  MapRef box = target.kind() == AnyKind::map ? doc.map(root_of(target))
                                            : doc.map(std::string(target.as_string()));
  if (kind == "map") {
    REQUIRE(box.map(key).connected());
  } else if (kind == "array") {
    REQUIRE(box.array(key).connected());
  } else {
    REQUIRE(box.text(key).connected());
  }
}

void insert_map_element(Doc& doc, const Any& target, const Any& op) {
  MapRef nested = script_array(doc, target).insert_map(index_field(op, "index"));
  REQUIRE(nested.connected());
  for (const Any& write : field(op, "writes").as_array().items) {
    const auto& pair = write.as_array().items;
    REQUIRE(nested.set(std::string(pair[0].as_string()), pair[1]).has_value());
  }
}

void insert_text_element(Doc& doc, const Any& target, const Any& op) {
  TextRef nested = script_array(doc, target).insert_text(index_field(op, "index"));
  REQUIRE(nested.connected());
  REQUIRE(nested.insert(0, string_field(op, "text")).has_value());
}

void run_op(Doc& doc, Log& log, Observers& observers, const Any& op) {
  const std::string action = string_field(op, "do");
  if (action == "observe") {
    observers.add(log, doc, op);
  } else if (action == "group") {
    Any origin;
    if (has_field(op, "origin") && field(op, "origin").kind() != AnyKind::null) {
      origin = Any{field(op, "origin").as_string()};
    }
    auto guard = doc.transact(origin);
    for (const Any& child : field(op, "ops").as_array().items) {
      run_op(doc, log, observers, child);
    }
  } else if (action == "map_set") {
    REQUIRE(script_map(doc, field(op, "target"))
                .set(string_field(op, "key"), field(op, "value"))
                .has_value());
  } else if (action == "map_delete") {
    script_map(doc, field(op, "target")).erase(string_field(op, "key"));
  } else if (action == "map_create") {
    create_nested(doc, field(op, "target"), string_field(op, "key"), string_field(op, "kind"));
  } else if (action == "array_insert") {
    REQUIRE(script_array(doc, field(op, "target"))
                .insert(index_field(op, "index"), script_values(op)));
  } else if (action == "array_insert_map") {
    insert_map_element(doc, field(op, "target"), op);
  } else if (action == "array_insert_text") {
    insert_text_element(doc, field(op, "target"), op);
  } else if (action == "text_insert") {
    REQUIRE(script_text(doc, field(op, "target"))
                .insert(index_field(op, "index"), string_field(op, "text"))
                .has_value());
  } else {
    FAIL("unknown op " << action);
  }
}

void check_timeline(const Log& log, const Any& expected) {
  const auto& calls = expected.as_array().items;
  REQUIRE_EQ(log.calls.size(), calls.size());
  for (std::size_t index = 0; index < calls.size(); ++index) {
    CAPTURE(index);
    const Call& call = log.calls[index];
    CHECK_EQ(call.observer, string_field(calls[index], "observer"));
    CHECK_EQ(call.origin, to_json(field(calls[index], "origin")));
    const auto& events = field(calls[index], "events").as_array().items;
    REQUIRE_EQ(call.events.size(), events.size());
    for (std::size_t event = 0; event < events.size(); ++event) {
      CAPTURE(event);
      CHECK_EQ(call.events[event], to_json(events[event]));
    }
  }
}

}  // namespace

// tests/differential/gen_deep.mjs: nested maps, arrays and texts, observed shallow and deep, locally
// and through a remote apply. Every call, its origin and its events must match Yjs's.
TEST_CASE("yjs deep events replay to the same paths, changes and order") {
  const std::string text = read_fixture(std::string(TEST_FIXTURE_DIR) + "/deep_events.json");
  const auto parsed = parse_json(text);
  REQUIRE(parsed.has_value());

  std::size_t scenarios = 0;
  std::size_t calls = 0;
  for (const Any& entry : field(*parsed, "scenarios").as_array().items) {
    CAPTURE(std::string(field(entry, "name").as_string()));
    const bool gc = field(entry, "gc").as_bool();
    std::vector<Doc> docs;
    std::vector<Log> logs;
    for (const Any& client : field(entry, "clients").as_array().items) {
      docs.emplace_back(static_cast<std::uint64_t>(client.as_integer()), gc);
      logs.emplace_back();
    }
    Observers observers;
    for (const Any& op : field(entry, "ops").as_array().items) {
      const std::string action = string_field(op, "do");
      if (action == "sync") {
        Doc& from = docs[index_field(op, "from")];
        Doc& to = docs[index_field(op, "to")];
        REQUIRE(to.apply_update(from.encode_state_as_update(to.state_vector())).has_value());
        continue;
      }
      const std::size_t peer = index_field(op, "peer");
      run_op(docs[peer], logs[peer], observers, op);
    }
    const auto& timeline = field(entry, "timeline").as_array().items;
    for (std::size_t peer = 0; peer < docs.size(); ++peer) {
      CAPTURE(peer);
      check_timeline(logs[peer], timeline[peer]);
      calls += logs[peer].calls.size();
    }
    const auto& finals = field(entry, "finals").as_array().items;
    for (std::size_t peer = 0; peer < docs.size(); ++peer) {
      CAPTURE(peer);
      CHECK_EQ(docs[peer].map("root").to_json(), std::string(field(finals[peer], "map").as_string()));
      CHECK_EQ(docs[peer].array("a").to_json(),
               std::string(field(finals[peer], "array").as_string()));
      CHECK_EQ(to_json(Any{docs[peer].text("t").to_string()}),
               std::string(field(finals[peer], "text").as_string()));
      CHECK_EQ(hex_of(docs[peer].encode_state_as_update()),
               std::string(field(finals[peer], "state").as_string()));
    }
    ++scenarios;
  }
  CHECK_EQ(scenarios, 5u);
  MESSAGE(calls << " observer calls match yjs");
}

namespace {

// A deep observer that writes to the document it observes: the write opens a transaction inside the
// dispatch, and Yjs cleans it up after the current one.
struct EditingContext {
  MapRef root;
  std::vector<std::string> keys;
};

void editing_callback(void* raw, std::span<const Event> events) {
  auto& context = *static_cast<EditingContext*>(raw);
  for (const Event& event : events) {
    for (const MapChange& change : event.keys()) {
      context.keys.push_back(std::string(change.key));
    }
  }
  if (context.keys.size() == 1) {
    REQUIRE(context.root.set("second", 2).has_value());
  }
}

}  // namespace

TEST_CASE("a deep observer may edit the document during dispatch") {
  Doc doc(1);
  EditingContext context{doc.map("root"), {}};
  REQUIRE(context.root.map("inner").connected());
  Connection connection = context.root.observe_deep(editing_callback, &context);
  REQUIRE(context.root.set("first", 1).has_value());
  CHECK(context.keys == (std::vector<std::string>{"first", "second"}));
  // The nested map handle was created before the observer was registered, so the document holds
  // three keys: inner, first and the second the callback wrote.
  CHECK_EQ(context.root.size(), 3u);
  CHECK(connection.connected());
}

namespace {

struct UnsubscribingContext {
  MapRef root;
  Connection connection;
  int calls = 0;
};

void unsubscribing_callback(void* raw, std::span<const Event> events) {
  auto& context = *static_cast<UnsubscribingContext*>(raw);
  ++context.calls;
  CHECK_FALSE(events.empty());
  context.connection.disconnect();
}

}  // namespace

TEST_CASE("a deep observer may unsubscribe itself during dispatch") {
  Doc doc(1);
  UnsubscribingContext context{doc.map("root"), {}, 0};
  context.connection = context.root.observe_deep(unsubscribing_callback, &context);
  REQUIRE(context.root.set("first", 1).has_value());
  CHECK_EQ(context.calls, 1);
  CHECK_FALSE(context.connection.connected());
  REQUIRE(context.root.set("second", 2).has_value());
  CHECK_EQ(context.calls, 1);
}

namespace {

struct DroppingContext {
  MapRef root;
  std::optional<MapRef> inner;
  int calls = 0;
};

void dropping_callback(void* raw, std::span<const Event> events) {
  auto& context = *static_cast<DroppingContext*>(raw);
  ++context.calls;
  CHECK_FALSE(events.empty());
  context.inner.reset();
}

}  // namespace

TEST_CASE("a deep observer may drop a handle to the changed type during dispatch") {
  Doc doc(1);
  DroppingContext context{doc.map("root"), std::nullopt, 0};
  context.inner = context.root.map("inner");
  REQUIRE(context.inner->connected());
  Connection connection = context.root.observe_deep(dropping_callback, &context);
  REQUIRE(context.inner->set("k", 1).has_value());
  CHECK_EQ(context.calls, 1);
  CHECK_FALSE(context.inner.has_value());
  CHECK(connection.connected());
  CHECK_EQ(context.root.map("inner").to_json(), "{\"k\":1}");
}
