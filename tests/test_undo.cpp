// yjs/src/utils/UndoManager.js and yjs/tests/undo-redo.tests.js: the JS cases are ported one by one,
// and tests/fixtures/undo.json replays scripted edits and undo steps against Yjs's own bytes.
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
#include "ycpp/text.hpp"
#include "ycpp/undo_manager.hpp"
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

const std::pmr::vector<Any>& items(const Any& value) {
  return value.as_array().items;
}

void must(std::expected<void, Error> result) {
  REQUIRE_MESSAGE(result.has_value(), "operation refused");
}

void must(bool done) {
  REQUIRE_MESSAGE(done, "operation refused");
}

void insert_all(ArrayRef array, std::size_t index, std::initializer_list<Any> values) {
  const std::vector<Any> copy(values);
  REQUIRE(array.insert(index, std::span<const Any>(copy.data(), copy.size())));
}

// A second document that receives the first one's edits, so a test can tell a local edit from a peer's.
void sync(Doc& from, Doc& to) {
  REQUIRE(to.apply_update(from.encode_state_as_update(to.state_vector())).has_value());
}

const Any remote_origin = Any{"remote"};

}

TEST_CASE("undo: a text insert is undone and redone") {
  Doc doc(100);
  UndoManager manager(doc);
  manager.add_to_scope(std::nullopt, "t");
  TextRef text = doc.text("t");
  must(text.insert(0, "hello"));
  CHECK(text.to_string() == "hello");
  CHECK(manager.can_undo());
  CHECK(manager.undo());
  CHECK(text.to_string() == "");
  CHECK(manager.can_redo());
  CHECK(manager.redo());
  CHECK(text.to_string() == "hello");
}

TEST_CASE("undo: an insert and its delete in one transaction stay together") {
  Doc doc(101);
  UndoManager manager(doc);
  manager.add_to_scope(std::nullopt, "t");
  TextRef text = doc.text("t");
  {
    const Doc::TransactionGuard guard = doc.transact();
    must(text.insert(0, "abc"));
    text.erase(0, 3);
  }
  CHECK(text.to_string() == "");
  CHECK(manager.undo());
  // The transaction deleted what it inserted, so there is nothing to restore and nothing to remove.
  CHECK(text.to_string() == "");
}

TEST_CASE("undo: only the tracked edit is undone while a peer's edits interleave") {
  Doc local(102);
  Doc peer(103);
  UndoManager manager(local);
  manager.add_to_scope(std::nullopt, "t");
  TextRef text = local.text("t");
  must(text.insert(0, "abc"));
  sync(local, peer);

  {
    const Doc::TransactionGuard guard = peer.transact(remote_origin);
    must(peer.text("t").insert(3, "def"));
  }
  sync(peer, local);
  CHECK(text.to_string() == "abcdef");

  must(text.insert(6, "ghi"));
  CHECK(text.to_string() == "abcdefghi");
  CHECK(manager.undo());
  CHECK(text.to_string() == "abcdef");
  CHECK(manager.undo());
  CHECK(text.to_string() == "def");
}

TEST_CASE("undo: array edits are undone in order") {
  Doc doc(104);
  UndoManager manager(doc);
  manager.add_to_scope(std::nullopt, "a");
  ArrayRef array = doc.array("a");
  insert_all(array, 0, {Any{std::int64_t{1}}, Any{std::int64_t{2}}, Any{std::int64_t{3}}});
  REQUIRE(array.erase(0, 1));
  CHECK(array.to_json() == "[2,3]");
  CHECK(manager.undo());
  CHECK(array.to_json() == "[1,2,3]");
  CHECK(manager.redo());
  CHECK(array.to_json() == "[2,3]");
}

TEST_CASE("undo: a nested type inside a scoped array is undone with it") {
  Doc doc(105);
  UndoManager manager(doc);
  manager.add_to_scope(std::nullopt, "a");
  MapRef nested = doc.array("a").insert_map(0);
  REQUIRE(nested.set("k", Any{"v"}));
  CHECK(doc.array("a").to_json() == "[{\"k\":\"v\"}]");
  CHECK(manager.undo());
  CHECK(doc.array("a").to_json() == "[]");
}

TEST_CASE("undo: map values are undone and redone") {
  Doc doc(106);
  UndoManager manager(doc);
  manager.add_to_scope(std::nullopt, "m");
  MapRef map = doc.map("m");
  REQUIRE(map.set("k", Any{std::int64_t{1}}));
  CHECK(manager.undo());
  CHECK_FALSE(map.contains("k"));
  CHECK(manager.redo());
  CHECK(map.get("k") != nullptr);
}

TEST_CASE("undo: a peer's map value survives when remote changes are ignored") {
  Doc local(107);
  Doc peer(108);
  UndoOptions options;
  options.ignore_remote_map_changes = true;
  UndoManager manager(local, options);
  manager.add_to_scope(std::nullopt, "m");
  MapRef map = local.map("m");
  REQUIRE(map.set("x", Any{std::int64_t{1}}));
  sync(local, peer);
  {
    const Doc::TransactionGuard guard = peer.transact(remote_origin);
    REQUIRE(peer.map("m").set("x", Any{std::int64_t{2}}));
  }
  sync(peer, local);
  CHECK(manager.undo());
  CHECK(map.get("x")->as_integer() == 2);
}

TEST_CASE("undo: a scope limits the manager to its own type") {
  Doc doc(109);
  UndoManager first(doc);
  UndoManager second(doc);
  first.add_to_scope(std::nullopt, "one");
  second.add_to_scope(std::nullopt, "two");
  must(doc.text("one").insert(0, "a"));
  must(doc.text("two").insert(0, "b"));
  CHECK(first.can_undo());
  CHECK(second.can_undo());
  CHECK(first.undo());
  CHECK(doc.text("one").to_string() == "");
  CHECK(doc.text("two").to_string() == "b");
  CHECK(second.undo());
  CHECK(doc.text("two").to_string() == "");
}

TEST_CASE("undo: a manager with no scope records nothing until one is added") {
  Doc doc(110);
  UndoManager manager(doc);
  must(doc.text("t").insert(0, "abc"));
  CHECK_FALSE(manager.can_undo());
  manager.add_to_scope(std::nullopt, "t");
  must(doc.text("t").insert(3, "def"));
  CHECK(manager.can_undo());
}

TEST_CASE("undo: the whole document can be the scope") {
  Doc doc(111);
  UndoManager manager(doc);
  manager.add_to_scope(doc);
  MapRef nested = doc.array("a").insert_map(0);
  REQUIRE(nested.set("k", Any{"v"}));
  CHECK(manager.undo());
  CHECK(doc.array("a").to_json() == "[]");
}

TEST_CASE("undo: a tracked origin is recorded and an untracked one is not") {
  Doc doc(112);
  UndoManager manager(doc);
  manager.add_to_scope(std::nullopt, "t");
  manager.add_tracked_origin(remote_origin);
  TextRef text = doc.text("t");
  {
    const Doc::TransactionGuard guard = doc.transact(Any{"elsewhere"});
    must(text.insert(0, "skip"));
  }
  CHECK_FALSE(manager.can_undo());
  {
    const Doc::TransactionGuard guard = doc.transact(remote_origin);
    must(text.insert(4, "keep"));
  }
  CHECK(manager.can_undo());
  CHECK(manager.undo());
  CHECK(text.to_string() == "skip");
}

TEST_CASE("undo: a capture window folds edits into one stack item") {
  std::uint64_t clock = 1000;
  Doc doc(113);
  UndoOptions options;
  options.capture_timeout = 100;
  options.now = [](void* context) { return *static_cast<std::uint64_t*>(context); };
  options.now_context = &clock;
  UndoManager manager(doc, options);
  manager.add_to_scope(std::nullopt, "t");
  TextRef text = doc.text("t");
  must(text.insert(0, "a"));
  clock += 50;
  must(text.insert(1, "b"));
  REQUIRE(manager.undo_stack().size() == 1);
  CHECK(manager.undo());
  CHECK(text.to_string() == "");

  CHECK(manager.redo());
  clock += 500;
  must(text.insert(2, "c"));
  CHECK(manager.undo_stack().size() == 2);
}

TEST_CASE("undo: stop capturing ends the group early") {
  std::uint64_t clock = 1000;
  Doc doc(114);
  UndoOptions options;
  options.capture_timeout = 10000;
  options.now = [](void* context) { return *static_cast<std::uint64_t*>(context); };
  options.now_context = &clock;
  UndoManager manager(doc, options);
  manager.add_to_scope(std::nullopt, "t");
  TextRef text = doc.text("t");
  must(text.insert(0, "a"));
  clock += 10;
  manager.stop_capturing();
  must(text.insert(1, "b"));
  CHECK(manager.undo_stack().size() == 2);
}

TEST_CASE("undo: the stacks grow, shrink and clear") {
  Doc doc(115);
  UndoManager manager(doc);
  manager.add_to_scope(std::nullopt, "t");
  TextRef text = doc.text("t");
  CHECK_FALSE(manager.can_undo());
  CHECK_FALSE(manager.can_redo());
  must(text.insert(0, "a"));
  must(text.insert(1, "b"));
  CHECK(manager.undo_stack().size() == 1);
  CHECK(manager.undo());
  CHECK(manager.undo_stack().empty());
  CHECK(manager.redo_stack().size() == 1);
  manager.clear();
  CHECK_FALSE(manager.can_undo());
  CHECK_FALSE(manager.can_redo());
}

TEST_CASE("undo: added, updated and popped events report the stack item") {
  Doc doc(116);
  UndoManager manager(doc);
  manager.add_to_scope(std::nullopt, "t");
  struct Log {
    std::vector<StackEventKind> kinds;
    std::vector<StackItemType> types;
  } log;
  const std::uint64_t id = manager.observe(
      [](void* context, const StackEvent& event) {
        auto& seen = *static_cast<Log*>(context);
        seen.kinds.push_back(event.kind);
        seen.types.push_back(event.type);
        REQUIRE(event.stack_item != nullptr);
        REQUIRE(event.origin != nullptr);
      },
      &log);
  must(doc.text("t").insert(0, "a"));
  CHECK(log.kinds == std::vector<StackEventKind>{StackEventKind::added});
  manager.undo();
  CHECK(log.kinds == std::vector<StackEventKind>{StackEventKind::added, StackEventKind::popped});
  CHECK(log.types == std::vector<StackItemType>{StackItemType::undo, StackItemType::redo});
  manager.remove_observer(id);
  const std::size_t seen = log.kinds.size();
  must(doc.text("t").insert(0, "b"));
  CHECK(log.kinds.size() == seen);
}

TEST_CASE("undo: a delete filter can refuse the undo") {
  Doc doc(117);
  UndoOptions options;
  struct Filter {
    bool allow = false;
    int calls = 0;
  } filter;
  UndoManager manager(doc, options);
  manager.set_delete_filter(
      [](void* context, const ID&) {
        auto& state = *static_cast<Filter*>(context);
        ++state.calls;
        return state.allow;
      },
      &filter);
  manager.add_to_scope(std::nullopt, "t");
  TextRef text = doc.text("t");
  must(text.insert(0, "abc"));
  CHECK_FALSE(manager.undo());
  CHECK(text.to_string() == "abc");
  CHECK(filter.calls > 0);
}

TEST_CASE("undo: an xml element and its attributes are undone") {
  Doc doc(118);
  UndoManager manager(doc);
  manager.add_to_scope(std::nullopt, "f");
  XmlFragmentRef fragment = doc.xml_fragment("f");
  const std::optional<XmlElementRef> element = fragment.insert_element(0, "div");
  REQUIRE(element.has_value());
  CHECK(fragment.to_string() == "<div></div>");
  CHECK(manager.undo());
  CHECK(fragment.to_string() == "");
  CHECK(manager.redo());
  REQUIRE(fragment.length() == 1);
  const std::optional<XmlNodeRef> node = fragment.get(0);
  REQUIRE(node.has_value());
  CHECK(as_element(*node).set_attribute("k", Any{"v"}));
  CHECK(fragment.to_string() == "<div k=\"v\"></div>");
  CHECK(manager.undo());
  CHECK(fragment.to_string() == "<div></div>");
}

AnyMap sum_meta(void*, const AnyMap& left, const AnyMap& right) {
  AnyMap merged;
  merged.entries.emplace_back(std::pmr::string("count"),
                              Any{left.entries[0].second.as_integer() +
                                  right.entries[0].second.as_integer()});
  return merged;
}

TEST_CASE("undo: StackItem merges its delete sets and folds meta with a handler") {
  DeleteSet left_deletes;
  left_deletes.add(1, 0, 2);
  DeleteSet left_insertions;
  left_insertions.add(1, 2, 1);
  StackItem left(std::move(left_deletes), std::move(left_insertions));
  left.meta.entries.emplace_back(std::pmr::string("count"), Any{std::int64_t{1}});

  DeleteSet right_deletes;
  right_deletes.add(1, 3, 1);
  DeleteSet right_insertions;
  StackItem right(std::move(right_deletes), std::move(right_insertions));
  right.meta.entries.emplace_back(std::pmr::string("count"), Any{std::int64_t{2}});

  left.merge(right);
  CHECK(left.deletions.range_count() == 2);
  CHECK(left.insertions.range_count() == 1);
  CHECK(left.meta.entries.size() == 1);
  CHECK(left.meta.entries[0].second.as_integer() == 1);
  const StackItem summed = StackItem::merge(left, right, sum_meta);
  REQUIRE(summed.meta.entries.size() == 1);
  CHECK(summed.meta.entries[0].second.as_integer() == 3);
}

TEST_CASE("undo: the recorded bytes match Yjs") {
  const std::expected<Any, Error> parsed = parse_json(read_fixture(TEST_FIXTURE_DIR "/undo.json"));
  REQUIRE(parsed.has_value());
  const std::pmr::vector<Any>& scenarios = items(field(*parsed, "scenarios"));
  REQUIRE(scenarios.size() == 5);
  for (const Any& scenario : scenarios) {
    CAPTURE(string_field(scenario, "name"));
    Doc doc(static_cast<std::uint64_t>(field(scenario, "client").as_integer()),
            !field(scenario, "gc").as_bool());
    const Any& scope = field(scenario, "scope");
    UndoOptions options;
    options.capture_timeout = static_cast<std::uint64_t>(field(scenario, "captureTimeout").as_integer());
    options.ignore_remote_map_changes = field(scenario, "ignoreRemoteMapChanges").as_bool();
    UndoManager manager(doc, options);
    const std::string root = string_field(scope, "root");
    const std::string kind = string_field(scope, "kind");
    manager.add_to_scope(std::nullopt, root);
    const Any& captures = field(scenario, "captures");

    auto target_text = [&doc, &root]() -> TextRef { return doc.text(root); };
    auto target_array = [&doc, &root]() -> ArrayRef { return doc.array(root); };
    auto target_map = [&doc, &root]() -> MapRef { return doc.map(root); };

    for (const Any& op : items(field(scenario, "ops"))) {
      const std::string action = string_field(op, "op");
      if (action == "text.insert") {
        must(target_text().insert(index_field(op, "index"), string_field(op, "text")));
      } else if (action == "text.delete") {
        target_text().erase(index_field(op, "index"), index_field(op, "len"));
      } else if (action == "text.format") {
        must(target_text().format(index_field(op, "index"), index_field(op, "len"),
                                  field(op, "attributes").as_map()));
      } else if (action == "array.insert") {
        const std::pmr::vector<Any>& values = items(field(op, "values"));
        must(target_array().insert(index_field(op, "index"),
                                   std::span<const Any>(values.data(), values.size())));
      } else if (action == "array.delete") {
        must(target_array().erase(index_field(op, "index"), index_field(op, "len")));
      } else if (action == "map.set") {
        must(target_map().set(string_field(op, "key"), field(op, "value")));
      } else if (action == "map.delete") {
        must(target_map().erase(string_field(op, "key")));
      } else if (action == "undo") {
        CHECK(manager.undo());
      } else if (action == "redo") {
        CHECK(manager.redo());
      } else if (action == "stop_capturing") {
        manager.stop_capturing();
      } else if (action == "capture") {
        const Any& expected = field(captures, string_field(op, "label"));
        CHECK(hex_of(doc.encode_state_as_update()) == string_field(expected, "v1"));
        CHECK(hex_of(doc.encode_state_as_update_v2()) == string_field(expected, "v2"));
      } else {
        REQUIRE_MESSAGE(false, "unknown op " << action);
      }
    }
    (void)kind;
  }
}

TEST_CASE("undo: an undo runs in a transaction whose origin is the manager's own") {
  Doc doc(119);
  UndoManager first(doc);
  UndoManager second(doc);
  first.add_to_scope(std::nullopt, "t");
  second.add_to_scope(std::nullopt, "t");
  CHECK(!(first.origin() == second.origin()));

  struct Recorder {
    Doc* doc = nullptr;
    std::vector<Any> origins;
  } recorder;
  recorder.doc = &doc;
  const Connection connection = doc.on_update(
      [](void* context, std::span<const byte>) {
        auto& seen = *static_cast<Recorder*>(context);
        seen.origins.push_back(seen.doc->origin());
      },
      &recorder);

  must(doc.text("t").insert(0, "abc"));
  REQUIRE(recorder.origins.size() == 1);
  CHECK(recorder.origins[0].kind() == AnyKind::null);

  CHECK(first.undo());
  REQUIRE(recorder.origins.size() == 2);
  CHECK(recorder.origins[1] == first.origin());
  CHECK_FALSE(recorder.origins[1] == second.origin());
}
