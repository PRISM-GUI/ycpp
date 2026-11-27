// ArrayRef: local editing, delivery-order independence and Yjs byte parity.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <algorithm>
#include <cstdint>
#include <memory_resource>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/array.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/json.hpp"
#include "ycpp/map.hpp"
#include "ycpp/text.hpp"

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

namespace {

// One observed event: the delta as JSON, the way tests/differential/gen_array_events.mjs records it.
struct EventLog {
  std::vector<std::string> deltas;
};

// The array a script op names: the root "a", or the array under a map key.
ArrayRef script_array(Doc& doc, const Any& target) {
  if (target.kind() != AnyKind::map) {
    return doc.array("a");
  }
  return doc.map(std::string(field(target, "root").as_string()))
      .array(std::string(field(target, "key").as_string()));
}

std::vector<Any> script_values(const Any& op) {
  std::vector<Any> values;
  for (const Any& value : field(op, "values").as_array().items) {
    values.push_back(value);
  }
  return values;
}

void observe_array(ArrayRef& array, EventLog& log) {
  // The log outlives the array handle, and the observer runs inside the callback with the delta the
  // document computed for the transaction.
  array.observe(
      [](void* context, std::span<const Any> delta) {
        AnyArray ops{std::pmr::vector<Any>{delta.begin(), delta.end()}};
        static_cast<EventLog*>(context)->deltas.push_back(ycpp::to_json(Any{std::move(ops)}));
      },
      &log);
}

}  // namespace

// tests/differential/gen_array_events.mjs: scripted Yjs sessions whose YArrayEvent deltas, final
// contents and states are compared here.
TEST_CASE("yjs array events replay to the same deltas, contents and state") {
  const std::string text = read_fixture(std::string(TEST_FIXTURE_DIR) + "/array_events.json");
  const auto parsed = parse_json(text);
  REQUIRE(parsed.has_value());

  std::size_t compared_events = 0;
  for (const Any& entry : field(*parsed, "scenarios").as_array().items) {
    CAPTURE(std::string(field(entry, "name").as_string()));
    const bool gc = field(entry, "gc").as_bool();
    std::vector<Doc> docs;
    std::vector<EventLog> logs;
    for (const Any& client : field(entry, "clients").as_array().items) {
      docs.emplace_back(static_cast<std::uint64_t>(client.as_integer()), gc);
      logs.emplace_back();
    }
    for (const Any& op : field(entry, "ops").as_array().items) {
      const std::string action = std::string(field(op, "do").as_string());
      if (action == "sync") {
        Doc& from = docs[static_cast<std::size_t>(field(op, "from").as_integer())];
        Doc& to = docs[static_cast<std::size_t>(field(op, "to").as_integer())];
        REQUIRE(to.apply_update(from.encode_state_as_update(to.state_vector())).has_value());
        continue;
      }
      Doc& doc = docs[static_cast<std::size_t>(field(op, "peer").as_integer())];
      if (action == "observe") {
        const std::size_t peer = static_cast<std::size_t>(field(op, "peer").as_integer());
        ArrayRef target = script_array(doc, field(op, "target"));
        REQUIRE(target.connected());
        observe_array(target, logs[peer]);
      } else if (action == "insert") {
        const std::vector<Any> values = script_values(op);
        ArrayRef target = script_array(doc, field(op, "target"));
        REQUIRE(target.insert(static_cast<std::size_t>(field(op, "index").as_integer()), values));
      } else if (action == "erase") {
        ArrayRef target = script_array(doc, field(op, "target"));
        target.erase(static_cast<std::size_t>(field(op, "index").as_integer()),
                     static_cast<std::size_t>(field(op, "len").as_integer()));
      } else if (action == "insert_map") {
        MapRef nested = doc.array("a").insert_map(
            static_cast<std::size_t>(field(op, "index").as_integer()));
        REQUIRE(nested.connected());
        for (const Any& write : field(op, "writes").as_array().items) {
          const auto& pair = write.as_array().items;
          REQUIRE(nested.set(std::string(pair[0].as_string()), pair[1]).has_value());
        }
      } else if (action == "insert_text") {
        TextRef nested = doc.array("a").insert_text(
            static_cast<std::size_t>(field(op, "index").as_integer()));
        REQUIRE(nested.connected());
        REQUIRE(nested.insert(0, field(op, "text").as_string()).has_value());
      } else if (action == "insert_array") {
        ArrayRef nested = doc.array("a").insert_array(
            static_cast<std::size_t>(field(op, "index").as_integer()));
        REQUIRE(nested.connected());
        REQUIRE(nested.insert(0, script_values(op)));
      } else if (action == "map_array") {
        MapRef box = doc.map(std::string(field(op, "root").as_string()));
        ArrayRef nested = box.array(std::string(field(op, "key").as_string()));
        REQUIRE(nested.connected());
        REQUIRE(nested.insert(0, script_values(op)));
      } else if (action == "map_text") {
        MapRef box = doc.map(std::string(field(op, "root").as_string()));
        TextRef nested = box.text(std::string(field(op, "key").as_string()));
        REQUIRE(nested.connected());
        REQUIRE(nested.insert(0, field(op, "text").as_string()).has_value());
      } else {
        FAIL("unknown op " << action);
      }
    }

    const auto& events = field(entry, "events").as_array().items;
    for (std::size_t peer = 0; peer < logs.size(); ++peer) {
      const auto& expected = events[peer].as_array().items;
      REQUIRE_EQ(logs[peer].deltas.size(), expected.size());
      for (std::size_t index = 0; index < expected.size(); ++index) {
        CAPTURE(peer);
        CHECK_EQ(logs[peer].deltas[index], ycpp::to_json(expected[index]));
        ++compared_events;
      }
    }
    const auto& finals = field(entry, "finals").as_array().items;
    for (std::size_t peer = 0; peer < docs.size(); ++peer) {
      CAPTURE(peer);
      CHECK_EQ(docs[peer].array("a").to_json(),
               std::string(field(finals[peer], "array").as_string()));
      CHECK_EQ(docs[peer].map("root").to_json(),
               std::string(field(finals[peer], "map").as_string()));
      CHECK_EQ(hex_of(docs[peer].encode_state_as_update()),
               std::string(field(finals[peer], "state").as_string()));
    }
  }
  MESSAGE(compared_events << " event deltas match yjs");
}

namespace {

// Counts what the document asks its resource for: a board's arena has no way to hand memory back, so
// the total requested bytes, not the peak, is what a long merge costs it.
class CountingResource : public std::pmr::memory_resource {
public:
  explicit CountingResource(std::pmr::memory_resource* upstream = std::pmr::new_delete_resource())
      : upstream_(upstream) {}

  std::size_t total() const { return total_; }
  std::size_t peak() const { return peak_; }

private:
  void* do_allocate(std::size_t bytes, std::size_t alignment) override {
    total_ += bytes;
    current_ += bytes;
    peak_ = std::max(peak_, current_);
    return upstream_->allocate(bytes, alignment);
  }

  void do_deallocate(void* block, std::size_t bytes, std::size_t alignment) override {
    current_ -= bytes;
    upstream_->deallocate(block, bytes, alignment);
  }

  bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }

  std::pmr::memory_resource* upstream_;
  std::size_t total_ = 0;
  std::size_t current_ = 0;
  std::size_t peak_ = 0;
};

}  // namespace

// One transaction that appends a value at a time fuses into a single content run on commit. Appending
// into that run one struct at a time reallocates the buffer once per struct, and every intermediate
// buffer stays in the heap: 12 000 values cost about 3.4 GB of virtual memory before this reserved the
// run's length first. The budget here is four times the values themselves.
TEST_CASE("merging a long content run stays linear in memory") {
  constexpr std::int64_t count = 12000;
  CountingResource counter;
  std::size_t before_merge = 0;
  {
    Doc doc(1, false, &counter);
    {
      const Doc::TransactionGuard guard = doc.transact();
      ArrayRef array = doc.array("a");
      for (std::int64_t index = 0; index < count; ++index) {
        REQUIRE(array.push_back(Any{index}));
      }
      // Everything the document holds before cleanup runs; the commit below is what merges the run.
      before_merge = counter.total();
    }
    REQUIRE_EQ(doc.array("a").length(), static_cast<std::size_t>(count));
  }
  const std::size_t content = static_cast<std::size_t>(count) * sizeof(Any);
  const std::size_t merge_bytes = counter.total() - before_merge;
  MESSAGE("merging " << count << " values requested " << merge_bytes << " bytes, peak "
                     << counter.peak() << " bytes live at once, " << content
                     << " bytes of content");
  CHECK_LT(merge_bytes, 4 * content);
}

TEST_CASE("nested element accessors return only the requested kind") {
  Doc doc(1);
  ArrayRef array = doc.array("a");
  const MapRef map0 = array.insert_map(0);
  const TextRef text1 = array.insert_text(1);
  const ArrayRef array2 = array.insert_array(2);
  REQUIRE(map0.connected());
  REQUIRE(text1.connected());
  REQUIRE(array2.connected());
  REQUIRE(array.push_back(Any{1}));

  const ArrayRef handle = doc.array("a");
  CHECK(handle.child_map(0).connected());
  CHECK(handle.child_map(0).same_as(map0));
  CHECK_FALSE(handle.child_text(0).connected());
  CHECK_FALSE(handle.child_array(0).connected());

  CHECK(handle.child_text(1).same_as(text1));
  CHECK_FALSE(handle.child_map(1).connected());
  CHECK_FALSE(handle.child_array(1).connected());

  CHECK(handle.child_array(2).same_as(array2));
  CHECK_FALSE(handle.child_map(2).connected());
  CHECK_FALSE(handle.child_text(2).connected());

  for (const std::size_t index : {std::size_t{3}, std::size_t{4}}) {
    CHECK_FALSE(handle.child_map(index).connected());
    CHECK_FALSE(handle.child_text(index).connected());
    CHECK_FALSE(handle.child_array(index).connected());
  }
  CHECK_FALSE(ArrayRef{}.child_array(0).connected());
}

TEST_CASE("a nested array holds its own elements") {
  Doc doc(1);
  ArrayRef outer = doc.array("a");
  ArrayRef inner = outer.insert_array(0);
  REQUIRE(inner.connected());
  REQUIRE(inner.push_back(Any{"x"}));
  REQUIRE(inner.push_back(Any{"y"}));
  CHECK_EQ(inner.to_json(), R"(["x","y"])");
  CHECK_EQ(outer.to_json(), R"([["x","y"]])");
  CHECK_EQ(outer.length(), 1u);
  CHECK(outer.child_array(0).same_as(inner));
}
