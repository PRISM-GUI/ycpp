// YText.toDelta with snapshots: Yjs's own snapshot tests are ported case by case, the ychange marks
// are checked on formatted runs, and tests/fixtures/text_snapshot.json (built by
// tests/differential/gen_text_snapshot.mjs) compares the deltas node produced for the same edits.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/array.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/json.hpp"
#include "ycpp/snapshot.hpp"
#include "ycpp/text.hpp"

namespace {

using ycpp::Any;
using ycpp::AnyArray;
using ycpp::AnyMap;
using ycpp::byte;
using ycpp::Connection;
using ycpp::Doc;
using ycpp::Error;
using ycpp::ID;
using ycpp::Snapshot;
using ycpp::TextRef;
using ycpp::TextRun;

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

std::string text_of(std::string_view hex) {
  std::string text;
  text.reserve(hex.size() / 2);
  for (std::size_t index = 0; index + 1 < hex.size(); index += 2) {
    text.push_back(static_cast<char>(hex_digit(hex[index]) * 16 + hex_digit(hex[index + 1])));
  }
  return text;
}

const Any* find(const Any& value, std::string_view key) {
  if (value.kind() != ycpp::AnyKind::map) {
    return nullptr;
  }
  for (const auto& entry : value.as_map().entries) {
    if (entry.first == key) {
      return &entry.second;
    }
  }
  return nullptr;
}

const Any& member(const Any& value, std::string_view key) {
  const Any* found = find(value, key);
  REQUIRE_MESSAGE(found != nullptr, "missing member " << key);
  return *found;
}

// `[{"insert": "x"}, ...]` as our JSON writer renders it, in insertion order.
std::string delta_json(std::span<const Any> delta) {
  std::pmr::vector<Any> ops;
  for (const Any& operation : delta) {
    ops.push_back(operation);
  }
  return ycpp::to_json(Any{AnyArray{std::move(ops)}});
}

AnyMap map_of(std::initializer_list<std::pair<std::string_view, Any>> entries) {
  AnyMap map;
  for (const auto& entry : entries) {
    map.entries.emplace_back(entry.first, entry.second);
  }
  return map;
}

std::vector<Any> ops_of(std::initializer_list<Any> list) { return {list}; }

Any insert_op(std::string_view text) { return Any{map_of({{"insert", Any{text}}})}; }
Any retain_op(std::int64_t count) { return Any{map_of({{"retain", Any{count}}})}; }
Any delete_op(std::int64_t count) { return Any{map_of({{"delete", Any{count}}})}; }

void must(const std::expected<void, Error>& result) { REQUIRE(result.has_value()); }

// The ychange attribute of a run, or nullptr when the run carries none.
const Any* ychange_of(const TextRun& run) {
  for (const auto& entry : run.attributes.entries) {
    if (entry.first == "ychange") {
      return &entry.second;
    }
  }
  return nullptr;
}

std::expected<Any, Error> load_fixture() {
  const std::string path = std::string(TEST_FIXTURE_DIR) + "/text_snapshot.json";
  return ycpp::parse_json(read_text_file(path));
}

const Snapshot& marked(const std::vector<std::pair<std::string, Snapshot>>& marks,
                       std::string_view name) {
  for (const auto& [label, snapshot] : marks) {
    if (label == name) {
      return snapshot;
    }
  }
  REQUIRE_MESSAGE(false, "missing snapshot " << std::string(name));
  return marks.front().second;
}

}

// yjs/tests/y-text.tests.js testSnapshot, with the same expected deltas.
TEST_CASE("to_delta at a snapshot and between two snapshots") {
  Doc doc(1, /*gc=*/false);
  TextRef text = doc.text("test");
  must(text.apply_delta(ops_of({insert_op("abcd")})));
  const Snapshot first = doc.snapshot();
  must(text.apply_delta(ops_of({retain_op(1), insert_op("x"), delete_op(1)})));
  CHECK_EQ(text.to_string(), "axcd");
  const Snapshot second = doc.snapshot();
  must(text.apply_delta(ops_of({retain_op(2), delete_op(1), insert_op("x"), delete_op(1)})));
  CHECK_EQ(text.to_string(), "axx");

  CHECK_EQ(delta_json(text.to_delta(&first, nullptr)), R"([{"insert":"abcd"}])");
  CHECK_EQ(delta_json(text.to_delta(&second, nullptr)), R"([{"insert":"axcd"}])");
  CHECK_EQ(delta_json(text.to_delta(&second, &first)),
           R"([{"insert":"a"},{"insert":"x","attributes":{"ychange":{"type":"added"}}},{"insert":"b","attributes":{"ychange":{"type":"removed"}}},{"insert":"cd"}])");
}

// yjs/tests/y-text.tests.js testSnapshotDeleteAfter: the later insert is invisible at the snapshot.
TEST_CASE("an insert after the snapshot is dropped") {
  Doc doc(1, /*gc=*/false);
  TextRef text = doc.text("test");
  must(text.apply_delta(ops_of({insert_op("abcd")})));
  const Snapshot first = doc.snapshot();
  must(text.apply_delta(ops_of({retain_op(4), insert_op("e")})));
  CHECK_EQ(text.to_string(), "abcde");
  CHECK_EQ(delta_json(text.to_delta(&first, nullptr)), R"([{"insert":"abcd"}])");
}

// yjs/tests/y-doc.tests.js testSnapshots: only an insert after the snapshot, so one added run.
TEST_CASE("an insert after the snapshot is marked added") {
  Doc doc(1, /*gc=*/false);
  TextRef text = doc.text("text");
  must(text.apply_delta(ops_of({insert_op("hello")})));
  const Snapshot previous = doc.snapshot();
  must(text.apply_delta(ops_of({retain_op(5), insert_op(" world")})));
  const Snapshot next = doc.snapshot();
  CHECK_EQ(delta_json(text.to_delta(&next, &previous)),
           R"([{"insert":"hello"},{"insert":" world","attributes":{"ychange":{"type":"added"}}}])");
}

// Added and removed runs in one text, keeping the formatting in force; the callback sees the ids.
TEST_CASE("ychange marks sit on formatted runs and name their items") {
  Doc doc(1, /*gc=*/false);
  TextRef text = doc.text("root");
  must(text.apply_delta(ops_of({insert_op("abcd")})));
  must(text.apply_delta(ops_of({Any{map_of({{"retain", Any{std::int64_t{4}}},
                                              {"attributes", Any{map_of({{"bold", Any{true}}})}}})}})));
  const Snapshot first = doc.snapshot();
  must(text.apply_delta(ops_of({retain_op(1), delete_op(1)})));
  must(text.apply_delta(ops_of({retain_op(2), Any{map_of({{"insert", Any{"X"}},
                                                          {"attributes",
                                                           Any{map_of({{"italic", Any{true}}})}}})}})));
  const Snapshot second = doc.snapshot();

  CHECK_EQ(delta_json(text.to_delta(&second, &first)),
           R"([{"insert":"a","attributes":{"bold":true}},{"insert":"b","attributes":{"bold":true,"ychange":{"type":"removed"}}},{"insert":"c","attributes":{"bold":true}},{"insert":"X","attributes":{"italic":true,"ychange":{"type":"added"}}},{"insert":"d","attributes":{"bold":true}}])");

  std::vector<std::pair<std::string, ID>> asked;
  const auto compute = [&asked](std::string_view type, ID id) {
    asked.emplace_back(std::string(type), id);
    return Any{map_of({{"type", Any{type}}, {"user", Any{static_cast<std::int64_t>(id.client)}}})};
  };
  CHECK_EQ(delta_json(text.to_delta(&second, &first, compute)),
           R"([{"insert":"a","attributes":{"bold":true}},{"insert":"b","attributes":{"bold":true,"ychange":{"type":"removed","user":1}}},{"insert":"c","attributes":{"bold":true}},{"insert":"X","attributes":{"italic":true,"ychange":{"type":"added","user":1}}},{"insert":"d","attributes":{"bold":true}}])");
  REQUIRE_EQ(asked.size(), 2);
  CHECK_EQ(asked[0].first, "removed");
  CHECK_EQ(asked[1].first, "added");

  const std::vector<TextRun> runs = text.runs(&second, &first);
  REQUIRE_EQ(runs.size(), 5);
  CHECK_EQ(runs[0].text, "a");
  CHECK_EQ(runs[1].text, "b");
  CHECK_EQ(runs[2].text, "c");
  CHECK_EQ(runs[3].text, "X");
  CHECK_EQ(runs[4].text, "d");
  CHECK_EQ(runs[1].id, asked[0].second);
  CHECK_EQ(runs[3].id, asked[1].second);
  REQUIRE(ychange_of(runs[0]) == nullptr);
  REQUIRE(ychange_of(runs[1]) != nullptr);
  REQUIRE(ychange_of(runs[2]) == nullptr);
  REQUIRE(ychange_of(runs[3]) != nullptr);
  REQUIRE(ychange_of(runs[4]) == nullptr);
  CHECK_EQ(ychange_of(runs[1])->as_map().entries[0].second.as_string(), "removed");
  CHECK_EQ(ychange_of(runs[3])->as_map().entries[0].second.as_string(), "added");
  // The runs keep their formatting: bold around the marks, italic inside the added one.
  REQUIRE_EQ(runs[1].attributes.entries.size(), 2);
  CHECK_EQ(runs[3].attributes.entries.size(), 2);

  // Every run starts at its own item: Yjs writes the same client for every struct of this document,
  // and each run names a different item of it.
  for (const TextRun& run : runs) {
    CHECK_EQ(run.id.client, 1u);
  }
  for (std::size_t index = 0; index < runs.size(); ++index) {
    for (std::size_t other = index + 1; other < runs.size(); ++other) {
      CHECK(runs[index].id != runs[other].id);
    }
  }
  const std::vector<TextRun> now = text.runs();
  REQUIRE_EQ(now.size(), 3);
  CHECK_EQ(now[0].text, "ac");
  CHECK_EQ(now[1].text, "X");
  CHECK_EQ(now[2].text, "d");
  CHECK_EQ(now[0].id, runs[0].id);
  CHECK_EQ(now[1].id, runs[3].id);
  CHECK_EQ(now[2].id, runs[4].id);
}

TEST_CASE("null snapshots read the current state") {
  Doc doc(1, /*gc=*/false);
  TextRef text = doc.text("root");
  must(text.apply_delta(ops_of({insert_op("abcd")})));
  const Snapshot first = doc.snapshot();
  must(text.apply_delta(ops_of({retain_op(1), insert_op("x"), delete_op(1)})));
  const Snapshot second = doc.snapshot();

  CHECK_EQ(delta_json(text.to_delta(nullptr, nullptr)), delta_json(text.to_delta()));
  CHECK_EQ(delta_json(text.to_delta(&second, &first)), delta_json(text.to_delta(nullptr, &first)));
  CHECK_EQ(text.runs(nullptr, nullptr).size(), text.runs().size());
  const std::vector<TextRun> plain = text.runs();
  const std::vector<TextRun> through = text.runs(&second, &second);
  REQUIRE_EQ(plain.size(), through.size());
  for (std::size_t index = 0; index < plain.size(); ++index) {
    CHECK_EQ(plain[index].text, through[index].text);
    CHECK_EQ(plain[index].id, through[index].id);
    CHECK_EQ(plain[index].attributes, through[index].attributes);
  }
}

TEST_CASE("a snapshot from another document does not crash") {
  Doc doc(1, /*gc=*/false);
  TextRef text = doc.text("root");
  must(text.apply_delta(ops_of({insert_op("abcd")})));
  Doc other(99, /*gc=*/false);
  must(other.text("root").apply_delta(ops_of({insert_op("zz")})));
  const Snapshot foreign = other.snapshot();

  CHECK(text.to_delta(&foreign, nullptr).empty());
  CHECK(text.runs(&foreign, nullptr).empty());
  // Against a foreign snapshot every current item is newer, so the default mark is "added".
  CHECK_EQ(delta_json(text.to_delta(nullptr, &foreign)),
           R"([{"insert":"abcd","attributes":{"ychange":{"type":"added"}}}])");
}

namespace {

void count_updates(void* context, std::span<const byte>) {
  ++*static_cast<int*>(context);
}

// Reads the past state from inside an update observer, i.e. while the transaction that wrote it
// dispatches.
struct ReadInObserver {
  TextRef* text = nullptr;
  const Snapshot* previous = nullptr;
  std::vector<Any> delta;
  std::vector<TextRun> runs;
  int fired = 0;
};

void read_in_observer(void* context, std::span<const byte>) {
  auto& probe = *static_cast<ReadInObserver*>(context);
  ++probe.fired;
  probe.delta = probe.text->to_delta(nullptr, probe.previous);
  probe.runs = probe.text->runs(nullptr, probe.previous);
}

}

// Yjs wraps the splits and the walk of toDelta in one transaction, whose cleanup merges the split
// halves back. A read must therefore leave the encoding (one struct per item) as it found it, and
// report no update.
TEST_CASE("reading a snapshot leaves the store and the observers alone") {
  Doc doc(1, /*gc=*/false);
  TextRef text = doc.text("root");
  must(text.apply_delta(ops_of({insert_op("ab")})));
  const Snapshot first = doc.snapshot();
  // The second insert merges into the first at transaction cleanup, so the snapshot boundary now
  // falls inside one struct and the read has to split it.
  must(text.apply_delta(ops_of({retain_op(2), insert_op("cd")})));
  const std::vector<byte> state = doc.encode_state_as_update();

  int updates = 0;
  Connection connection = doc.on_update(count_updates, &updates);

  CHECK_EQ(delta_json(text.to_delta(&first, nullptr)), R"([{"insert":"ab"}])");
  CHECK_EQ(text.runs(&first, nullptr).size(), 1);
  CHECK_EQ(delta_json(text.to_delta(nullptr, &first)),
           R"([{"insert":"ab"},{"insert":"cd","attributes":{"ychange":{"type":"added"}}}])");
  CHECK_EQ(text.runs(nullptr, &first).size(), 2);
  CHECK_EQ(updates, 0);
  CHECK(doc.encode_state_as_update() == state);

  // A second read splits the same boundary again and still changes nothing.
  CHECK_EQ(delta_json(text.to_delta(&first, nullptr)), R"([{"insert":"ab"}])");
  CHECK_EQ(updates, 0);
  CHECK(doc.encode_state_as_update() == state);
  connection.disconnect();
}

// A read from inside an observer opens its own transaction, which the cleanup queue drains once the
// dispatch that opened it is done. The document must end up encoded like one that never read.
TEST_CASE("a snapshot read from an update observer does not disturb the transaction") {
  Doc doc(1, /*gc=*/false);
  TextRef text = doc.text("root");
  must(text.apply_delta(ops_of({insert_op("abcd")})));
  const Snapshot first = doc.snapshot();

  ReadInObserver probe{&text, &first, {}, {}, 0};
  Connection connection = doc.on_update(read_in_observer, &probe);
  must(text.apply_delta(ops_of({retain_op(4), insert_op("e")})));
  connection.disconnect();

  CHECK_EQ(probe.fired, 1);
  CHECK_EQ(delta_json(probe.delta),
           R"([{"insert":"abcd"},{"insert":"e","attributes":{"ychange":{"type":"added"}}}])");
  REQUIRE_EQ(probe.runs.size(), 2);
  CHECK_EQ(probe.runs[1].text, "e");

  Doc twin(1, /*gc=*/false);
  TextRef twin_text = twin.text("root");
  must(twin_text.apply_delta(ops_of({insert_op("abcd")})));
  must(twin_text.apply_delta(ops_of({retain_op(4), insert_op("e")})));
  CHECK(doc.encode_state_as_update() == twin.encode_state_as_update());
}

// The same edits replayed through node: tests/differential/gen_text_snapshot.mjs.
TEST_CASE("the snapshot deltas match node's") {
  const std::expected<Any, Error> root = load_fixture();
  REQUIRE(root.has_value());
  for (const Any& entry : member(*root, "cases").as_array().items) {
    const std::string name = std::string(member(entry, "name").as_string());
    CAPTURE(name);
    Doc doc(1, /*gc=*/false);
    TextRef text = doc.text("root");
    std::vector<std::pair<std::string, Snapshot>> marks;
    for (const Any& step : member(entry, "steps").as_array().items) {
      const auto& raw = member(step, "ops").as_array().items;
      must(text.apply_delta(std::vector<Any>(raw.begin(), raw.end())));
      if (const Any* mark = find(step, "mark"); mark != nullptr) {
        marks.emplace_back(std::string(mark->as_string()), doc.snapshot());
      }
    }
    CHECK_EQ(text.to_string(), std::string(member(entry, "text").as_string()));
    for (const Any& capture : member(entry, "captures").as_array().items) {
      const Snapshot& snapshot = marked(marks, member(capture, "snapshot").as_string());
      const Any* previous = find(capture, "prev");
      const std::vector<Any> delta =
          previous == nullptr
              ? text.to_delta(&snapshot, nullptr)
              : text.to_delta(&snapshot, &marked(marks, previous->as_string()));
      CHECK_EQ(delta_json(delta), text_of(member(capture, "delta").as_string()));
      if (const Any* with_user = find(capture, "delta_with_user"); with_user != nullptr) {
        const auto compute = [](std::string_view type, ID id) {
          return Any{map_of(
              {{"type", Any{type}}, {"user", Any{static_cast<std::int64_t>(id.client)}}})};
        };
        CHECK_EQ(delta_json(text.to_delta(&snapshot, &marked(marks, previous->as_string()), compute)),
                 text_of(with_user->as_string()));
      }
    }
  }
}
