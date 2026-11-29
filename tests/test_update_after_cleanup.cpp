// tests/differential/gen_update_after_cleanup.mjs: the bytes Yjs emits from `on_update` for one local
// transaction. Yjs writes them after its cleanup (Transaction.js cleanupTransactions: gc, then the
// merges, then writeUpdateMessageFromTransaction), so content deleted before the transaction ends
// leaves as a GC struct and the items one transaction added leave as one merged struct.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdint>
#include <cstdio>
#include <functional>
#include <span>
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

std::string read_text_file(const std::string& path) {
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

struct Case {
  std::string name;
  bool gc = true;
  std::size_t transactions = 0;
  std::vector<std::string> updates;
  std::string state;
};

std::vector<Case> load_cases() {
  const std::string text =
      read_text_file(std::string(TEST_FIXTURE_DIR) + "/update_after_cleanup.json");
  const auto parsed = parse_json(text);
  REQUIRE(parsed.has_value());
  std::vector<Case> cases;
  for (const Any& entry : field(*parsed, "cases").as_array().items) {
    Case value;
    value.name = field(entry, "name").as_string();
    value.gc = field(entry, "gc").as_bool();
    value.transactions = static_cast<std::size_t>(field(entry, "transactions").as_integer());
    for (const Any& update : field(entry, "updates").as_array().items) {
      value.updates.emplace_back(update.as_string());
    }
    value.state = field(entry, "state").as_string();
    cases.push_back(std::move(value));
  }
  REQUIRE_EQ(cases.size(), 6);
  return cases;
}

// The edits gen_update_after_cleanup.mjs makes: one entry per local transaction, in the same order.
using Edits = std::function<void(Doc&)>;

std::vector<Edits> edit_groups(std::string_view name) {
  if (name == "deleted_in_same_transaction" || name == "deleted_content_kept") {
    return {[](Doc& doc) {
      TextRef text = doc.text("text");
      REQUIRE(text.insert(0, "secret").has_value());
      text.erase(0, 6);
    }};
  }
  if (name == "adjacent_inserts") {
    return {[](Doc& doc) {
      TextRef text = doc.text("text");
      REQUIRE(text.insert(0, "a").has_value());
      REQUIRE(text.insert(1, "b").has_value());
      REQUIRE(text.insert(2, "c").has_value());
    }};
  }
  if (name == "map_key_set_twice") {
    return {[](Doc& doc) {
      MapRef map = doc.map("map");
      REQUIRE(map.set("key", Any{"first"}));
      REQUIRE(map.set("key", Any{"second"}));
    }};
  }
  if (name == "array_push_then_delete") {
    return {[](Doc& doc) {
      ArrayRef array = doc.array("array");
      const Any values[] = {Any{"a"}, Any{"b"}, Any{"c"}};
      REQUIRE(array.insert(0, values));
      array.erase(1, 1);
    }};
  }
  if (name == "append_after_merge") {
    return {[](Doc& doc) { REQUIRE(doc.text("text").insert(0, "ab").has_value()); },
            [](Doc& doc) { REQUIRE(doc.text("text").insert(2, "cd").has_value()); }};
  }
  REQUIRE_MESSAGE(false, "no edits for " << name);
  return {};
}

std::vector<std::vector<byte>> recorded_updates;

void record_update(void*, std::span<const byte> update) {
  recorded_updates.emplace_back(update.begin(), update.end());
}

struct LateObserver {
  Doc* doc = nullptr;
  std::vector<std::vector<byte>> updates;
  Connection connection;
};

void collect_update(void* context, std::span<const byte> update) {
  static_cast<LateObserver*>(context)->updates.emplace_back(update.begin(), update.end());
}

// Registers a document-level update observer while the text dispatch runs: Yjs writes the update
// after the observers, so the newcomer still hears about the transaction.
void register_late_observer(void* context, std::span<const Any>) {
  LateObserver* probe = static_cast<LateObserver*>(context);
  if (probe->connection.connected()) {
    return;
  }
  probe->connection = probe->doc->on_update(collect_update, probe);
}

}

TEST_CASE("on_update sends what Yjs sends after the cleanup") {
  for (const Case& value : load_cases()) {
    CAPTURE(value.name);
    recorded_updates.clear();
    Doc doc(1, value.gc);
    Connection listening = doc.on_update(record_update);
    const std::vector<Edits> groups = edit_groups(value.name);
    REQUIRE_EQ(groups.size(), value.transactions);
    for (const Edits& edits : groups) {
      Doc::TransactionGuard transaction = doc.transact();
      edits(doc);
    }
    listening.disconnect();
    REQUIRE_EQ(recorded_updates.size(), value.updates.size());
    for (std::size_t index = 0; index < value.updates.size(); ++index) {
      CAPTURE(index);
      CHECK_MESSAGE(hex_of(recorded_updates[index]) == value.updates[index],
                    "update " << index << " of " << value.name << ": "
                              << hex_of(recorded_updates[index]));
    }
    CHECK_MESSAGE(hex_of(doc.encode_state_as_update()) == value.state, value.name << " state");
  }
}

TEST_CASE("an observer registered during the dispatch still gets the bytes") {
  LateObserver probe;
  Doc doc(1, true);
  probe.doc = &doc;
  TextRef text = doc.text("text");
  Connection observing = text.observe(register_late_observer, &probe);
  {
    Doc::TransactionGuard transaction = doc.transact();
    REQUIRE(text.insert(0, "abc").has_value());
  }
  observing.disconnect();
  probe.connection.disconnect();

  Doc twin(1, true);
  REQUIRE(twin.text("text").insert(0, "abc").has_value());
  REQUIRE_EQ(probe.updates.size(), 1);
  CHECK_MESSAGE(hex_of(probe.updates[0]) == hex_of(twin.encode_state_as_update()),
                hex_of(probe.updates[0]));
}
