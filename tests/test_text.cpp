// The text type against Yjs: tests/fixtures/text.json replays insert/erase/format/embed/delta steps
// recorded in node (tests/differential/gen_text.mjs), including the deltas observers are handed.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdio>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/array.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/json.hpp"
#include "ycpp/state_vector.hpp"
#include "ycpp/map.hpp"
#include "ycpp/text.hpp"

namespace {

using ycpp::Any;
using ycpp::AnyArray;
using ycpp::AnyMap;
using ycpp::byte;
using ycpp::Doc;
using ycpp::Encoder;
using ycpp::Error;
using ycpp::TextRef;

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

std::vector<byte> decode_hex(std::string_view hex) {
  std::vector<byte> bytes;
  bytes.reserve(hex.size() / 2);
  for (std::size_t index = 0; index + 1 < hex.size(); index += 2) {
    bytes.push_back(static_cast<byte>(hex_digit(hex[index]) * 16 + hex_digit(hex[index + 1])));
  }
  return bytes;
}

std::string text_of(std::string_view hex) {
  const std::vector<byte> bytes = decode_hex(hex);
  return std::string(bytes.begin(), bytes.end());
}

std::string hex_of(std::span<const byte> bytes) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string hex;
  hex.reserve(bytes.size() * 2);
  for (const byte value : bytes) {
    hex.push_back(digits[(value >> 4) & 0xf]);
    hex.push_back(digits[value & 0xf]);
  }
  return hex;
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
  REQUIRE_MESSAGE(found != nullptr, "missing member");
  return *found;
}

// `{insert: "x", attributes: {...}}` as our JSON writer renders it, in insertion order.
std::string delta_json(std::span<const Any> delta) {
  std::pmr::vector<Any> ops;
  for (const Any& operation : delta) {
    ops.push_back(operation);
  }
  return ycpp::to_json(Any{AnyArray{std::move(ops)}});
}

AnyMap attributes_of(const Any& step) {
  AnyMap attributes;
  const Any* given = find(step, "attributes");
  if (given == nullptr || given->kind() != ycpp::AnyKind::map) {
    return attributes;
  }
  for (const auto& entry : given->as_map().entries) {
    attributes.entries.emplace_back(entry.first, entry.second);
  }
  return attributes;
}

// A step that names no attributes was an insert without them, which inherits; `attributes: {}` was an
// explicit empty map, which turns the run's attributes off. The fixture keeps the difference.
bool names_attributes(const Any& step) {
  const Any* given = find(step, "attributes");
  return given != nullptr && given->kind() == ycpp::AnyKind::map;
}

std::expected<Any, Error> load_fixture() {
  const std::string path = std::string(TEST_FIXTURE_DIR) + "/text.json";
  return ycpp::parse_json(read_text_file(path));
}

const Any& case_named(const Any& root, std::string_view name) {
  const Any& cases = member(root, "cases");
  for (const Any& entry : cases.as_array().items) {
    if (member(entry, "name").as_string() == name) {
      return entry;
    }
  }
  REQUIRE_MESSAGE(false, "missing case " << std::string(name));
  return root;
}

std::vector<byte> encoded_state_vector(const Doc& doc) {
  Encoder encoder;
  doc.state_vector().encode(encoder);
  const std::span<const byte> bytes = encoder.bytes();
  return {bytes.begin(), bytes.end()};
}

struct Collected {
  std::vector<std::vector<Any>> deltas;
};

void collect_delta(void* context, std::span<const Any> delta) {
  auto* collected = static_cast<Collected*>(context);
  collected->deltas.emplace_back(delta.begin(), delta.end());
}

void check_step(const TextRef& text, const Any& step) {
  CAPTURE(member(step, "kind").as_string());
  CHECK_EQ(text.to_string(), std::string(member(step, "text").as_string()));
  CHECK_EQ(text.length(), member(step, "length").as_integer());
  CHECK_EQ(delta_json(text.to_delta()), text_of(member(step, "delta").as_string()));
}

void replay(const Any& test) {
  Doc doc(1, member(test, "gc").as_bool());
  TextRef text = doc.text("root");
  Collected collected;
  const ycpp::Connection watcher = text.observe(collect_delta, &collected);
  const Any& steps = member(test, "steps");
  for (const Any& step : steps.as_array().items) {
    const std::string_view kind = member(step, "kind").as_string();
    if (kind == "insert") {
      const auto index = static_cast<std::size_t>(member(step, "index").as_integer());
      const std::string_view value = member(step, "value").as_string();
      const std::expected<void, Error> done = names_attributes(step)
                                                  ? text.insert(index, value, attributes_of(step))
                                                  : text.insert(index, value);
      CHECK(done.has_value());
    } else if (kind == "insert_embed") {
      const auto index = static_cast<std::size_t>(member(step, "index").as_integer());
      (void)(names_attributes(step)
                 ? text.insert_embed(index, member(step, "value"), attributes_of(step))
                 : text.insert_embed(index, member(step, "value")));
    } else if (kind == "erase") {
      text.erase(static_cast<std::size_t>(member(step, "index").as_integer()),
                 static_cast<std::size_t>(member(step, "count").as_integer()));
    } else if (kind == "format") {
      (void)text.format(static_cast<std::size_t>(member(step, "index").as_integer()),
                  static_cast<std::size_t>(member(step, "count").as_integer()),
                  attributes_of(step));
    } else if (kind == "apply_delta") {
      std::vector<Any> delta;
      for (const Any& operation : member(step, "ops").as_array().items) {
        delta.push_back(operation);
      }
      const Any* sanitize = find(step, "sanitize");
      const bool clean = sanitize == nullptr || sanitize->as_bool();
      (void)text.apply_delta(delta, clean);
    } else if (kind == "update") {
      const std::vector<byte> update = decode_hex(member(step, "hex").as_string());
      REQUIRE(doc.apply_update(update).has_value());
    } else {
      REQUIRE_MESSAGE(false, "unknown step " << std::string(kind));
    }
    check_step(text, step);
  }

  CHECK_EQ(text.to_string(), std::string(member(test, "text").as_string()));
  CHECK_EQ(text.length(), member(test, "length").as_integer());
  CHECK_EQ(delta_json(text.to_delta()), text_of(member(test, "delta").as_string()));
  CHECK_EQ(encoded_state_vector(doc), decode_hex(member(test, "state_vector").as_string()));
  CHECK_EQ(doc.encode_state_as_update(), decode_hex(member(test, "state").as_string()));

  const Any& events = member(test, "events");
  const std::size_t observed = collected.deltas.size();

  REQUIRE_EQ(observed, events.as_array().items.size());
  for (std::size_t index = 0; index < observed; ++index) {
    CAPTURE(index);
    CHECK_EQ(delta_json(collected.deltas[index]),
             text_of(events.as_array().items[index].as_string()));
  }
  CHECK(watcher.connected());
}

}

TEST_CASE("local text steps match yjs") {
  const std::expected<Any, Error> fixture = load_fixture();
  REQUIRE(fixture.has_value());
  for (const std::string_view name :
       {"local_typing", "format_edits", "format_run", "sanitize_newline", "restore_skip", "emoji"}) {
    CAPTURE(name);
    replay(case_named(*fixture, name));
  }
}

TEST_CASE("apply delta matches yjs") {
  const std::expected<Any, Error> fixture = load_fixture();
  REQUIRE(fixture.has_value());
  replay(case_named(*fixture, "apply_delta"));
}

TEST_CASE("remote text updates match yjs") {
  const std::expected<Any, Error> fixture = load_fixture();
  REQUIRE(fixture.has_value());
  for (const std::string_view name : {"remote_sync", "concurrent"}) {
    CAPTURE(name);
    replay(case_named(*fixture, name));
  }
}

TEST_CASE("a text handle knows what it points at") {
  Doc doc(7);
  TextRef text = doc.text("root");
  CHECK(text.connected());
  CHECK(text.same_as(doc.text("root")));
  CHECK_FALSE(text.same_as(doc.text("other")));
  (void)text.insert(0, "abc");
  CHECK_EQ(text.length(), 3u);
  CHECK_EQ(text.to_string(), "abc");
  text.erase(1, 1);
  CHECK_EQ(text.to_string(), "ac");
  // Erasing past the end deletes what is there, as Yjs does.
  text.erase(1, 10);
  CHECK_EQ(text.to_string(), "a");
  CHECK_EQ(text.cleanup_formatting(), 0u);
}

TEST_CASE("a text refuses what a peer could not read back") {
  Doc doc(8);
  TextRef text = doc.text("root");
  CHECK(text.insert(0, "abc").has_value());
  // An ill-formed byte has no UTF-16 length, so it would corrupt every clock after it.
  CHECK_EQ(text.insert(0, "\xff"), std::unexpected(Error::malformed));
  AnyMap attributes;
  attributes.entries.emplace_back("\xff", Any{true});
  CHECK_EQ(text.format(0, 1, attributes), std::unexpected(Error::malformed));
  AnyMap bad_value;
  bad_value.entries.emplace_back("bold", Any{"\xff"});
  CHECK_EQ(text.format(0, 1, bad_value), std::unexpected(Error::malformed));
  CHECK_EQ(text.insert(0, "x", bad_value), std::unexpected(Error::malformed));
  CHECK_EQ(text.to_string(), "abc");
  CHECK_EQ(text.length(), 3u);

  // A negative or oversized retain/delete would wrap into a huge unsigned position.
  std::vector<Any> negative_retain{Any{AnyMap{std::pmr::vector<std::pair<std::pmr::string, Any>>{
      {"retain", Any{std::int64_t{-1}}}}}}};
  CHECK_EQ(text.apply_delta(negative_retain), std::unexpected(Error::malformed));
  std::vector<Any> negative_delete{Any{AnyMap{std::pmr::vector<std::pair<std::pmr::string, Any>>{
      {"delete", Any{std::int64_t{-5}}}}}}};
  CHECK_EQ(text.apply_delta(negative_delete), std::unexpected(Error::malformed));
  std::vector<Any> huge_retain{Any{AnyMap{std::pmr::vector<std::pair<std::pmr::string, Any>>{
      {"retain", Any{std::int64_t{0x100000000}}}}}}};
  CHECK_EQ(text.apply_delta(huge_retain), std::unexpected(Error::malformed));
  CHECK_EQ(text.to_string(), "abc");
}

// The expected bytes come from node: t.insert(0,'ab'), t.format(0,2,{bold:true}), then one insert.
TEST_CASE("an insert without attributes inherits the run's") {
  Doc doc(1);
  TextRef text = doc.text("root");
  REQUIRE(text.insert(0, "ab").has_value());
  AnyMap bold;
  bold.entries.emplace_back("bold", Any{true});
  REQUIRE(text.format(0, 2, bold).has_value());
  REQUIRE(text.insert(1, "x").has_value());
  CHECK_EQ(text.to_string(), "axb");
  CHECK_EQ(delta_json(text.to_delta()), R"([{"insert":"axb","attributes":{"bold":true}}])");
  CHECK_EQ(hex_of(doc.encode_state_as_update()),
           "01050100040104726f6f740161840100016246010004626f6c64047472756586010104626f6c64046e756c6cc4"
           "01000101017800");
}

TEST_CASE("an insert given an empty map turns the run's attributes off") {
  Doc doc(1);
  TextRef text = doc.text("root");
  REQUIRE(text.insert(0, "ab").has_value());
  AnyMap bold;
  bold.entries.emplace_back("bold", Any{true});
  REQUIRE(text.format(0, 2, bold).has_value());
  REQUIRE(text.insert(1, "y", AnyMap{}).has_value());
  CHECK_EQ(text.to_string(), "ayb");
  CHECK_EQ(delta_json(text.to_delta()),
           R"([{"insert":"a","attributes":{"bold":true}},{"insert":"y"},{"insert":"b","attributes":{"bold":true}}])");
  CHECK_EQ(hex_of(doc.encode_state_as_update()),
           "01070100040104726f6f740161840100016246010004626f6c64047472756586010104626f6c64046e756c6cc6"
           "0100010104626f6c64046e756c6cc4010401010179c60105010104626f6c64047472756500");
}

TEST_CASE("an insert given a map replaces the run's attributes") {
  Doc doc(1);
  TextRef text = doc.text("root");
  REQUIRE(text.insert(0, "ab").has_value());
  AnyMap bold;
  bold.entries.emplace_back("bold", Any{true});
  REQUIRE(text.format(0, 2, bold).has_value());
  AnyMap italic;
  italic.entries.emplace_back("italic", Any{true});
  REQUIRE(text.insert(1, "z", italic).has_value());
  CHECK_EQ(text.to_string(), "azb");
  CHECK_EQ(delta_json(text.to_delta()),
           R"([{"insert":"a","attributes":{"bold":true}},{"insert":"z","attributes":{"italic":true}},{"insert":"b","attributes":{"bold":true}}])");
  CHECK_EQ(hex_of(doc.encode_state_as_update()),
           "01090100040104726f6f740161840100016246010004626f6c64047472756586010104626f6c64046e756c6cc6"
           "01000101066974616c69630474727565c60104010104626f6c64046e756c6cc401050101017ac601060101066974"
           "616c6963046e756c6cc60107010104626f6c64047472756500");
}

// YText.insertEmbed passes `attributes || {}`, so neither overload inherits the run's formatting.
TEST_CASE("an embed never inherits the run's attributes") {
  const auto embed_state = [](TextRef& text, Doc& doc) {
    REQUIRE(text.insert(0, "ab").has_value());
    AnyMap bold;
    bold.entries.emplace_back("bold", Any{true});
    REQUIRE(text.format(0, 2, bold).has_value());
    return hex_of(doc.encode_state_as_update());
  };
  const std::string expected =
      "01070100040104726f6f740161840100016246010004626f6c64047472756586010104626f6c64046e756c6cc6"
      "0100010104626f6c64046e756c6cc501040101117b22696d616765223a22612e706e67227dc60105010104626f"
      "6c64047472756500";
  AnyMap image;
  image.entries.emplace_back("image", Any{"a.png"});

  Doc plain(1);
  TextRef plain_text = plain.text("root");
  const std::string before = embed_state(plain_text, plain);
  REQUIRE(plain_text.insert_embed(1, Any{image}).has_value());
  CHECK_EQ(plain_text.to_string(), "ab");
  CHECK_EQ(delta_json(plain_text.to_delta()),
           R"([{"insert":"a","attributes":{"bold":true}},{"insert":{"image":"a.png"}},{"insert":"b","attributes":{"bold":true}}])");
  CHECK_EQ(hex_of(plain.encode_state_as_update()), expected);

  Doc explicit_empty(1);
  TextRef empty_text = explicit_empty.text("root");
  CHECK_EQ(embed_state(empty_text, explicit_empty), before);
  REQUIRE(empty_text.insert_embed(1, Any{image}, AnyMap{}).has_value());
  CHECK_EQ(hex_of(explicit_empty.encode_state_as_update()), expected);
}

TEST_CASE("a shared type embedded in a text stays reachable by index") {
  Doc doc(7);
  TextRef text = doc.text("root");
  REQUIRE(text.insert(0, "ab").has_value());

  ycpp::MapRef map = text.insert_map(0);
  REQUIRE(map.connected());
  REQUIRE(map.set("k", Any{1}).has_value());
  ycpp::ArrayRef array = text.insert_array(2);
  REQUIRE(array.connected());
  const Any two{2};
  REQUIRE(array.insert(0, std::span<const Any>(&two, 1)));

  CHECK_EQ(text.length(), 4u);
  CHECK(text.child_map(0).same_as(map));
  CHECK(text.child_array(2).same_as(array));
  CHECK_FALSE(text.child_text(0).connected());
  CHECK_FALSE(text.child_map(1).connected());

  // The embed takes part in the delta as a value, as YText.insertEmbed writes it.
  CHECK_EQ(delta_json(text.to_delta()), R"([{"insert":{}},{"insert":"a"},{"insert":{}},{"insert":"b"}])");
}

TEST_CASE("a map refuses keys and values a peer could not read back") {
  Doc doc(9);
  ycpp::MapRef map = doc.map("root");
  CHECK_EQ(map.set("\xff", Any{1}), std::unexpected(Error::malformed));
  CHECK_EQ(map.set("ok", Any{std::string_view("\xff", 1)}), std::unexpected(Error::malformed));
  CHECK_FALSE(map.erase("\xff"));
  CHECK(map.set("ok", Any{1}).has_value());
  CHECK_EQ(doc.to_json("root"), R"({"ok":1})");
  // A root name is a string a peer reads back too, so it gets no handle at all.
  CHECK_FALSE(doc.map("\xff").connected());
  CHECK_FALSE(doc.text("\xff").connected());
}

TEST_CASE("a disconnected text handle answers instead of crashing") {
  Doc doc(10);
  // Doc::text refuses an ill-formed root name, and every method must survive that empty handle.
  ycpp::TextRef text = doc.text("\xff");
  REQUIRE_FALSE(text.connected());
  CHECK_EQ(text.length(), 0u);
  CHECK(text.to_string().empty());
  CHECK(text.to_delta().empty());
  CHECK_EQ(text.cleanup_formatting(), 0u);
  CHECK_EQ(text.insert(0, "abc"), std::unexpected(Error::unsupported));
  CHECK_EQ(text.insert_embed(0, Any{1}), std::unexpected(Error::unsupported));
  text.erase(0, 1);
  CHECK_EQ(text.format(0, 1, ycpp::AnyMap{}), std::unexpected(Error::unsupported));
  const std::vector<Any> delta{Any{ycpp::AnyMap{}}};
  CHECK_EQ(text.apply_delta(delta), std::unexpected(Error::unsupported));
  CHECK_FALSE(text.observe(nullptr).connected());
}

TEST_CASE("a text position past the clock space is clamped, not wrapped") {
  Doc doc(11);
  ycpp::TextRef text = doc.text("root");
  REQUIRE(text.insert(0, "abc").has_value());
  // 2^32 + 1 used to land at 1; Yjs clamps such a position to the end of the text.
  const std::size_t past = std::size_t{1} << 32 | 1;
  CHECK(text.insert(past, "d").has_value());
  CHECK_EQ(text.to_string(), "abcd");
  text.erase(past, 1);
  CHECK_EQ(text.to_string(), "abcd");
}

TEST_CASE("a delta with one bad operation writes nothing") {
  Doc doc(12);
  ycpp::TextRef text = doc.text("root");
  REQUIRE(text.insert(0, "abc").has_value());
  std::pmr::vector<std::pair<std::pmr::string, Any>> fields;
  fields.emplace_back("insert", Any{std::string_view("xy")});
  std::pmr::vector<std::pair<std::pmr::string, Any>> bad;
  bad.emplace_back("retain", Any{std::int64_t{-3}});
  std::vector<Any> delta{Any{AnyMap{std::move(fields)}}, Any{AnyMap{std::move(bad)}}};
  CHECK_EQ(text.apply_delta(delta), std::unexpected(Error::malformed));
  // Half a delta would leave a state the caller never asked for.
  CHECK_EQ(text.to_string(), "abc");
}

TEST_CASE("a delta sync carries every run") {
  // Yjs leaves doc 2 at "defa"; a delta computed from a peer's state vector used to arrive empty.
  Doc first(2000, false);
  Doc second(2001, false);
  Doc third(2002, false);
  REQUIRE(first.text("t").insert(3, "def").has_value());
  const std::vector<byte> to_second = first.encode_state_as_update(second.state_vector());
  CHECK_EQ(hex_of(to_second), "0101d00f00040101740364656600");
  REQUIRE(second.apply_update(to_second).has_value());
  REQUIRE(second.text("t").insert(11, "a").has_value());
  const std::vector<byte> to_third = second.encode_state_as_update(third.state_vector());
  CHECK_EQ(hex_of(to_third), "0201d10f0084d00f02016101d00f00040101740364656600");
  REQUIRE(third.apply_update(to_third).has_value());
  CHECK_EQ(third.text("t").to_string(), "defa");
}

TEST_CASE("a document destroyed by its own map observer stops the dispatch") {
  struct Killer {
    std::unique_ptr<Doc>* slot = nullptr;
    std::size_t calls = 0;
  };
  auto doc = std::make_unique<Doc>(78);
  ycpp::MapRef map = doc->map("root");
  Killer killer{&doc};
  std::size_t after = 0;
  const ycpp::Connection first = map.observe([](void* context, std::span<const ycpp::MapChange>) {
    auto* state = static_cast<Killer*>(context);
    ++state->calls;
    state->slot->reset();
  }, &killer);
  const ycpp::Connection second = map.observe([](void* context, std::span<const ycpp::MapChange>) {
    ++*static_cast<std::size_t*>(context);
  }, &after);
  REQUIRE(map.set("a", Any{1}).has_value());
  CHECK_EQ(killer.calls, 1u);
  // The second observer belongs to a document that no longer exists, so it is never reached.
  CHECK_EQ(after, 0u);
  (void)first;
  (void)second;
}

TEST_CASE("a document destroyed by its own text observer stops the dispatch") {
  struct Killer {
    std::unique_ptr<Doc>* slot = nullptr;
    std::size_t calls = 0;
  };
  auto doc = std::make_unique<Doc>(79);
  ycpp::TextRef text = doc->text("root");
  Killer killer{&doc};
  std::size_t after = 0;
  const ycpp::Connection first = text.observe([](void* context, std::span<const Any>) {
    auto* state = static_cast<Killer*>(context);
    ++state->calls;
    state->slot->reset();
  }, &killer);
  const ycpp::Connection second = text.observe([](void* context, std::span<const Any>) {
    ++*static_cast<std::size_t*>(context);
  }, &after);
  REQUIRE(text.insert(0, "x").has_value());
  CHECK_EQ(killer.calls, 1u);
  // The second text observer belongs to a document that no longer exists.
  CHECK_EQ(after, 0u);
  (void)first;
  (void)second;
}

TEST_CASE("transact defaults to a null origin, as Yjs does") {
  struct Watch {
    Doc* doc = nullptr;
    ycpp::AnyKind seen = ycpp::AnyKind::undefined;
  };
  Doc doc(13);
  Watch watch{&doc};
  doc.on_update([](void* context, std::span<const byte>) {
    auto* state = static_cast<Watch*>(context);
    state->seen = state->doc->origin().kind();
  }, &watch);
  ycpp::Doc::TransactionGuard guard = doc.transact();
  REQUIRE(doc.map("root").set("a", Any{1}).has_value());
  guard.commit();
  CHECK_EQ(watch.seen, ycpp::AnyKind::null);
}
