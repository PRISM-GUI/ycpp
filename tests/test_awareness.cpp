// y-protocols/awareness.js and its testAwareness, plus the pycrdt 0.14.13 test_awareness.py semantics.
// The wire bytes come from tests/differential/gen_protocol.mjs.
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
#include "ycpp/awareness.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/json.hpp"
#include "ycpp/sync.hpp"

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

Any fixture() {
  const std::expected<Any, Error> parsed =
      parse_json(read_fixture(std::string(TEST_FIXTURE_DIR) + "/protocol.json"));
  REQUIRE(parsed.has_value());
  return *parsed;
}

std::vector<std::uint64_t> clients_of(std::initializer_list<std::uint64_t> values) {
  return std::vector<std::uint64_t>(values);
}

AwarenessMeta meta_of(const Awareness& awareness, std::uint64_t client) {
  const std::optional<AwarenessMeta> meta = awareness.meta_of(client);
  REQUIRE_MESSAGE(meta.has_value(), "no meta for client " << client);
  return meta.value_or(AwarenessMeta{});
}

Any map_of(std::initializer_list<std::pair<std::string, Any>> entries) {
  AnyMap map;
  for (const auto& entry : entries) {
    map.entries.emplace_back(std::pmr::string(entry.first), entry.second);
  }
  return Any{std::move(map)};
}

// What one observer saw: the changes, and the origin as the JSON a test can read.
struct Seen {
  AwarenessKind kind = AwarenessKind::change;
  std::vector<std::uint64_t> added;
  std::vector<std::uint64_t> updated;
  std::vector<std::uint64_t> removed;
  std::string origin;
};

struct Recorder {
  std::vector<Seen> seen;

  static void record(void* context, AwarenessKind kind, const AwarenessChanges& changes,
                     const Any& origin) {
    auto* self = static_cast<Recorder*>(context);
    self->seen.push_back(Seen{kind,
                              std::vector<std::uint64_t>(changes.added.begin(), changes.added.end()),
                              std::vector<std::uint64_t>(changes.updated.begin(),
                                                         changes.updated.end()),
                              std::vector<std::uint64_t>(changes.removed.begin(),
                                                         changes.removed.end()),
                              to_json(origin)});
  }

  std::vector<Seen> of(AwarenessKind kind) const {
    std::vector<Seen> result;
    for (const Seen& entry : seen) {
      if (entry.kind == kind) {
        result.push_back(entry);
      }
    }
    return result;
  }

  void clear() { seen.clear(); }
};

// y-protocols' testAwareness wire: every update a peer hears is re-encoded and applied to the other.
struct Relay {
  const Awareness* source = nullptr;
  Awareness* target = nullptr;
  std::uint64_t now_ms = 0;

  static void forward(void* context, AwarenessKind kind, const AwarenessChanges& changes,
                      const Any& origin) {
    if (kind != AwarenessKind::update) {
      return;
    }
    auto* self = static_cast<Relay*>(context);
    std::vector<std::uint64_t> clients{changes.added.begin(), changes.added.end()};
    clients.insert(clients.end(), changes.updated.begin(), changes.updated.end());
    clients.insert(clients.end(), changes.removed.begin(), changes.removed.end());
    const std::expected<std::pmr::vector<byte>, Error> encoded =
        self->source->encode_update(clients);
    if (encoded) {
      (void)self->target->apply_update(*encoded, origin, self->now_ms);
    }
  }
};

std::pmr::vector<byte> awareness_update(
    std::initializer_list<std::pair<std::uint64_t, std::pair<std::uint64_t, std::string>>> entries,
    std::pmr::memory_resource* memory = std::pmr::new_delete_resource()) {
  Encoder encoder(memory);
  encoder.write_var_uint(entries.size());
  for (const auto& entry : entries) {
    encoder.write_var_uint(entry.first);
    encoder.write_var_uint(entry.second.first);
    encoder.write_var_string(entry.second.second);
  }
  std::pmr::vector<byte> bytes(memory);
  bytes.assign(encoder.bytes().begin(), encoder.bytes().end());
  return bytes;
}

// The fixtures carry an update as a websocket frame body (length-prefixed); the API takes the bare
// update y-protocols hands to applyAwarenessUpdate.
std::pmr::vector<byte> bare_update(std::span<const byte> framed) {
  Decoder decoder(framed);
  const std::expected<std::span<const byte>, Error> payload = decoder.read_var_uint8_array_view();
  REQUIRE(payload.has_value());
  std::pmr::vector<byte> bytes;
  bytes.assign(payload->begin(), payload->end());
  return bytes;
}

}

TEST_CASE("y-protocols testAwareness") {
  Doc doc1(0);
  Doc doc2(1);
  Awareness aw1(doc1, 0);
  Awareness aw2(doc2, 0);
  // Constructing an Awareness marks the local client as present, so its first real state is an update.
  REQUIRE(aw1.local_state() != nullptr);
  CHECK(*aw1.local_state() == map_of({}));
  REQUIRE(aw1.meta_of(0).has_value());
  CHECK(meta_of(aw1, 0).clock == 0);

  Relay relay{&aw1, &aw2, 0};
  const std::uint64_t relay_id = aw1.observe(&Relay::forward, &relay);
  Recorder local_changes;
  Recorder remote_changes;
  aw1.observe(&Recorder::record, &local_changes);
  aw2.observe(&Recorder::record, &remote_changes);

  aw1.set_local_state(map_of({{"x", Any{3}}}), 0);
  REQUIRE(aw2.state_of(0) != nullptr);
  CHECK(*aw2.state_of(0) == map_of({{"x", Any{3}}}));
  REQUIRE(aw2.meta_of(0).has_value());
  CHECK(meta_of(aw2, 0).clock == 1);
  REQUIRE(remote_changes.of(AwarenessKind::change).size() == 1);
  CHECK(remote_changes.of(AwarenessKind::change).back().added == std::vector<std::uint64_t>{0});
  REQUIRE(local_changes.of(AwarenessKind::change).size() == 1);
  CHECK(local_changes.of(AwarenessKind::change).back().updated == std::vector<std::uint64_t>{0});
  CHECK(local_changes.of(AwarenessKind::change).back().added.empty());

  local_changes.clear();
  remote_changes.clear();
  aw1.set_local_state(map_of({{"x", Any{4}}}), 0);
  REQUIRE(aw2.state_of(0) != nullptr);
  CHECK(*aw2.state_of(0) == map_of({{"x", Any{4}}}));
  REQUIRE(local_changes.of(AwarenessKind::change).size() == 1);
  CHECK(local_changes.of(AwarenessKind::change).back().updated == std::vector<std::uint64_t>{0});
  REQUIRE(remote_changes.of(AwarenessKind::change).size() == 1);
  CHECK(remote_changes.of(AwarenessKind::change).back().updated == std::vector<std::uint64_t>{0});

  // The same value again bumps the clock but is not a change.
  local_changes.clear();
  remote_changes.clear();
  aw1.set_local_state(map_of({{"x", Any{4}}}), 0);
  CHECK(local_changes.of(AwarenessKind::change).empty());
  CHECK(local_changes.of(AwarenessKind::update).size() == 1);
  REQUIRE(aw2.meta_of(0).has_value());
  CHECK(meta_of(aw2, 0).clock == 3);

  local_changes.clear();
  remote_changes.clear();
  aw1.set_local_state(Any{}, 0);
  CHECK(aw1.local_state() == nullptr);
  CHECK(aw1.state_of(0) == nullptr);
  REQUIRE(local_changes.of(AwarenessKind::change).size() == 1);
  CHECK(local_changes.of(AwarenessKind::change).back().removed == std::vector<std::uint64_t>{0});
  CHECK(aw2.state_of(0) == nullptr);

  aw1.unobserve(relay_id);
  CHECK(aw1.state_count() == 0);
}

TEST_CASE("an empty local state is present from construction") {
  Doc doc(3);
  Awareness awareness(doc, 1000);
  REQUIRE(awareness.local_state() != nullptr);
  CHECK(awareness.local_state()->kind() == AnyKind::map);
  CHECK(awareness.local_state()->as_map().entries.empty());
  REQUIRE(awareness.meta_of(3).has_value());
  CHECK(meta_of(awareness, 3).clock == 0);
  CHECK(meta_of(awareness, 3).last_updated == 1000);
  CHECK(awareness.state_count() == 1);
}

TEST_CASE("set_local_state_field writes one key and needs a state") {
  Doc doc(4);
  Awareness awareness(doc, 0);
  awareness.set_local_state_field("name", Any{"alice"}, 0);
  REQUIRE(awareness.local_state() != nullptr);
  CHECK(*awareness.local_state() == map_of({{"name", Any{"alice"}}}));
  awareness.set_local_state_field("color", Any{"#ff0000"}, 0);
  CHECK(*awareness.local_state() ==
        map_of({{"name", Any{"alice"}}, {"color", Any{"#ff0000"}}}));

  awareness.set_local_state(Any{}, 0);
  awareness.set_local_state_field("name", Any{"bob"}, 0);
  CHECK(awareness.local_state() == nullptr);
}

TEST_CASE("a remote update adds, updates and removes a state") {
  Doc peer_doc(6);
  Awareness peer(peer_doc, 0);
  peer.set_local_state(map_of({{"name", Any{"bob"}}}), 0);

  Doc doc(7);
  Awareness awareness(doc, 1000);
  Recorder recorder;
  awareness.observe(&Recorder::record, &recorder);

  const std::expected<std::pmr::vector<byte>, Error> added = peer.encode_update(clients_of({6}));
  REQUIRE(added.has_value());
  REQUIRE(awareness.apply_update(*added, Any{"custom"}, 2000).has_value());
  REQUIRE(awareness.state_of(6) != nullptr);
  CHECK(*awareness.state_of(6) == map_of({{"name", Any{"bob"}}}));
  REQUIRE(awareness.meta_of(6).has_value());
  CHECK(meta_of(awareness, 6).clock == 1);
  CHECK(meta_of(awareness, 6).last_updated == 2000);
  REQUIRE(recorder.of(AwarenessKind::change).size() == 1);
  CHECK(recorder.of(AwarenessKind::change).back().added == std::vector<std::uint64_t>{6});
  CHECK(recorder.of(AwarenessKind::change).back().origin == "\"custom\"");

  // The same clock changes nothing, not even the timestamp.
  recorder.clear();
  REQUIRE(awareness.apply_update(*added, Any{"custom"}, 3000).has_value());
  CHECK(meta_of(awareness, 6).last_updated == 2000);
  CHECK(recorder.seen.empty());

  // A newer clock with the same value is an update, not a change.
  recorder.clear();
  peer.set_local_state(map_of({{"name", Any{"bob"}}}), 0);
  const std::expected<std::pmr::vector<byte>, Error> repeated = peer.encode_update(clients_of({6}));
  REQUIRE(repeated.has_value());
  REQUIRE(awareness.apply_update(*repeated, Any{"custom"}, 4000).has_value());
  CHECK(meta_of(awareness, 6).clock == 2);
  CHECK(recorder.of(AwarenessKind::change).empty());
  CHECK(recorder.of(AwarenessKind::update).size() == 1);

  recorder.clear();
  peer.set_local_state(Any{}, 0);
  const std::expected<std::pmr::vector<byte>, Error> removal = peer.encode_update(clients_of({6}));
  REQUIRE(removal.has_value());
  REQUIRE(awareness.apply_update(*removal, Any{"custom"}, 5000).has_value());
  CHECK(awareness.state_of(6) == nullptr);
  REQUIRE(recorder.of(AwarenessKind::change).size() == 1);
  CHECK(recorder.of(AwarenessKind::change).back().removed == std::vector<std::uint64_t>{6});
}

TEST_CASE("a peer cannot remove the local state") {
  Doc doc(7);
  Awareness awareness(doc, 1000);
  REQUIRE(awareness.meta_of(7).has_value());
  CHECK(meta_of(awareness, 7).clock == 0);

  const std::pmr::vector<byte> removal = awareness_update({{7, {1, "null"}}});
  REQUIRE(awareness.apply_update(removal, Any{"peer"}, 2000).has_value());
  CHECK(awareness.local_state() != nullptr);
  REQUIRE(awareness.meta_of(7).has_value());
  CHECK(meta_of(awareness, 7).clock == 2);
  CHECK(meta_of(awareness, 7).last_updated == 2000);
}

TEST_CASE("remove_states drops a peer and bumps the local clock") {
  Doc doc(7);
  Awareness awareness(doc, 0);
  REQUIRE(awareness.apply_update(awareness_update({{6, {1, "{\"name\":\"bob\"}"}}}), Any{"peer"}, 0)
              .has_value());
  CHECK(awareness.state_count() == 2);

  Recorder recorder;
  awareness.observe(&Recorder::record, &recorder);
  const std::vector<std::uint64_t> clients{6, 7};
  awareness.remove_states(clients, Any{"local"}, 1000);
  CHECK(awareness.state_count() == 0);
  REQUIRE(recorder.of(AwarenessKind::change).size() == 1);
  CHECK(recorder.of(AwarenessKind::change).back().removed == std::vector<std::uint64_t>{6, 7});
  CHECK(recorder.of(AwarenessKind::update).size() == 1);
  // The local entry keeps its place with a bumped clock, so a late update cannot resurrect it.
  REQUIRE(awareness.meta_of(7).has_value());
  CHECK(meta_of(awareness, 7).clock == 1);
}

TEST_CASE("check_outdated renews the local state and drops silent peers") {
  Doc doc(7);
  Awareness awareness(doc, 0);
  REQUIRE(awareness.apply_update(awareness_update({{6, {1, "{\"name\":\"bob\"}"}}}), Any{"peer"}, 0)
              .has_value());
  REQUIRE(awareness.apply_update(awareness_update({{8, {1, "{\"name\":\"carol\"}"}}}), Any{"peer"},
                                 0)
              .has_value());
  REQUIRE(meta_of(awareness, 7).clock == 0);

  // Half the timeout renews the local state and nothing else.
  CHECK(awareness.check_outdated(14999).empty());
  CHECK(meta_of(awareness, 7).clock == 0);
  CHECK(awareness.check_outdated(15000).empty());
  CHECK(meta_of(awareness, 7).clock == 1);
  CHECK(meta_of(awareness, 7).last_updated == 15000);
  CHECK(awareness.state_of(6) != nullptr);

  // The peers' own timeout is measured from their last update, not from the local one.
  CHECK(awareness.check_outdated(29999).empty());
  CHECK(awareness.state_of(6) != nullptr);

  Recorder recorder;
  awareness.observe(&Recorder::record, &recorder);
  const std::pmr::vector<std::uint64_t> removed = awareness.check_outdated(30000);
  CHECK(std::vector<std::uint64_t>(removed.begin(), removed.end()) ==
        std::vector<std::uint64_t>{6, 8});
  CHECK(awareness.state_of(6) == nullptr);
  CHECK(awareness.state_of(8) == nullptr);
  // The local state was renewed again at 30000 (its window is measured from 15000), so it stays.
  CHECK(awareness.local_state() != nullptr);
  CHECK(meta_of(awareness, 7).clock == 2);
  REQUIRE(recorder.of(AwarenessKind::change).size() == 1);
  CHECK(recorder.of(AwarenessKind::change).back().removed == std::vector<std::uint64_t>{6, 8});
  CHECK(recorder.of(AwarenessKind::change).back().origin == "\"timeout\"");
}

TEST_CASE("a removed local state is not renewed") {
  Doc doc(7);
  Awareness awareness(doc, 0);
  awareness.set_local_state(Any{}, 0);
  CHECK(awareness.check_outdated(20000).empty());
  CHECK(awareness.local_state() == nullptr);
}

TEST_CASE("encode and apply agree with the reference bytes") {
  const Any fixture_json = fixture();
  const Any& awareness_json = field(fixture_json, "awareness");
  const std::pmr::vector<byte> multi =
      bare_update(unhex(string_field(awareness_json, "encoded_multi")));
  const std::pmr::vector<byte> removal =
      bare_update(unhex(string_field(awareness_json, "encoded_removal")));

  Doc doc(5);
  Awareness awareness(doc, 0);
  REQUIRE(awareness.apply_update(multi, Any{"peer"}, 0).has_value());
  REQUIRE(awareness.state_of(6) != nullptr);
  CHECK(to_json(*awareness.state_of(6)) ==
        "{\"user\":{\"name\":\"bob\",\"color\":\"#00ff00\"},\"cursor\":{\"anchor\":1,\"head\":2}}");
  CHECK(to_json(*awareness.state_of(7)) ==
        "{\"user\":{\"name\":\"carol\",\"color\":\"#0000ff\"}}");
  CHECK(meta_of(awareness, 6).clock == 3);
  CHECK(meta_of(awareness, 7).clock == 9);

  // The same entries, re-encoded, are the byte sequence the reference produced.
  const std::vector<std::uint64_t> clients{6, 7};
  const std::expected<std::pmr::vector<byte>, Error> encoded = awareness.encode_update(clients);
  REQUIRE(encoded.has_value());
  CHECK(hex_of(*encoded) == hex_of(multi));

  REQUIRE(awareness.apply_update(removal, Any{"peer"}, 0).has_value());
  CHECK(awareness.state_of(8) == nullptr);
  CHECK(meta_of(awareness, 8).clock == 4);
}

TEST_CASE("the disconnect message is a single removal in the websocket body shape") {
  const Any fixture_json = fixture();
  const Any& awareness_json = field(fixture_json, "awareness");
  const std::vector<byte> removal = unhex(string_field(awareness_json, "encoded_removal"));
  // The length-prefixed update is what y-websocket hands a server after the type byte.
  CHECK(is_awareness_disconnect_message(removal));
  // The outer frame, the bare update, and one with a trailing byte are other shapes.
  CHECK_FALSE(is_awareness_disconnect_message(
      unhex(string_field(awareness_json, "encoded_removal_frame"))));
  CHECK_FALSE(is_awareness_disconnect_message(bare_update(removal)));
  std::vector<byte> trailing(removal.begin(), removal.end());
  trailing.push_back(byte{0});
  CHECK_FALSE(is_awareness_disconnect_message(trailing));
  CHECK_FALSE(is_awareness_disconnect_message(
      unhex(string_field(awareness_json, "encoded_all_frame"))));
  CHECK_FALSE(is_awareness_disconnect_message(
      unhex(string_field(awareness_json, "encoded_multi"))));
  CHECK_FALSE(is_awareness_disconnect_message(std::span<const byte>{}));

  // Two entries, one of them a removal, are not a disconnect.
  Encoder encoder;
  encoder.write_var_uint(2);
  encoder.write_var_uint(6);
  encoder.write_var_uint(1);
  encoder.write_var_string("{}");
  encoder.write_var_uint(8);
  encoder.write_var_uint(1);
  encoder.write_var_string("null");
  Encoder framed;
  framed.write_var_uint(encoder.bytes().size());
  framed.write_var_uint8_array(encoder.bytes());
  CHECK_FALSE(is_awareness_disconnect_message(framed.bytes()));

  // Nor is a removal that is not the whole payload.
  Encoder truncated;
  truncated.write_var_uint(1);
  truncated.write_var_uint(8);
  truncated.write_var_uint(1);
  truncated.write_var_string("nul");
  Encoder truncated_frame;
  truncated_frame.write_var_uint(truncated.bytes().size());
  truncated_frame.write_var_uint8_array(truncated.bytes());
  CHECK_FALSE(is_awareness_disconnect_message(truncated_frame.bytes()));
}

TEST_CASE("a client at clock zero is never recorded") {
  Doc doc(1);
  Awareness awareness(doc, 0);
  CHECK(awareness.client_count() == 1);

  Encoder encoder;
  encoder.write_var_uint(10000);
  for (std::uint64_t client = 100; client < 10100; ++client) {
    encoder.write_var_uint(client);
    encoder.write_var_uint(0);
    encoder.write_var_string("{\"x\":1}");
  }
  REQUIRE(awareness.apply_update(encoder.bytes(), Any{"peer"}, 0).has_value());
  CHECK(awareness.client_count() == 1);
  CHECK(awareness.state_count() == 1);
  CHECK_FALSE(awareness.meta_of(9999).has_value());
  CHECK_FALSE(awareness.meta_of(100).has_value());

  // A clock above zero is accepted, and the client is recorded from then on.
  REQUIRE(awareness.apply_update(awareness_update({{9999, {1, "{\"x\":1}"}}}), Any{"peer"}, 0)
              .has_value());
  CHECK(awareness.client_count() == 2);
  REQUIRE(awareness.meta_of(9999).has_value());
}

TEST_CASE("encode_update refuses a client it never heard from") {
  Doc doc(1);
  Awareness awareness(doc, 0);
  const std::vector<std::uint64_t> unknown{42};
  const std::expected<std::pmr::vector<byte>, Error> encoded = awareness.encode_update(unknown);
  REQUIRE_FALSE(encoded.has_value());
  CHECK(encoded.error() == Error::malformed);

  const std::vector<std::uint64_t> local{1};
  CHECK(awareness.encode_update(local).has_value());
}

namespace {

struct AddFlag {
  static std::expected<Any, Error> transform(void*, const Any& state) {
    if (state.kind() != AnyKind::map) {
      return state;
    }
    Any copy = state;
    AnyMap map;
    map.entries.emplace_back(std::pmr::string("flag"), Any{true});
    for (const auto& entry : copy.as_map().entries) {
      map.entries.push_back(entry);
    }
    return Any{std::move(map)};
  }
};

std::expected<Any, Error> refuse(void*, const Any&) { return std::unexpected(Error::malformed); }

}

TEST_CASE("modify_awareness_update rewrites every state and keeps the framing") {
  const Any fixture_json = fixture();
  const std::pmr::vector<byte> multi =
      bare_update(unhex(string_field(field(fixture_json, "awareness"), "encoded_multi")));

  const std::expected<std::pmr::vector<byte>, Error> modified =
      modify_awareness_update(multi, &AddFlag::transform, nullptr);
  REQUIRE(modified.has_value());

  Doc doc(5);
  Awareness awareness(doc, 0);
  REQUIRE(awareness.apply_update(*modified, Any{"peer"}, 0).has_value());
  REQUIRE(awareness.state_of(6) != nullptr);
  CHECK(to_json(*awareness.state_of(6)) ==
        "{\"flag\":true,\"user\":{\"name\":\"bob\",\"color\":\"#00ff00\"},\"cursor\":"
        "{\"anchor\":1,\"head\":2}}");
  CHECK(meta_of(awareness, 6).clock == 3);
  CHECK(meta_of(awareness, 7).clock == 9);

  const std::expected<std::pmr::vector<byte>, Error> failed =
      modify_awareness_update(multi, &refuse, nullptr);
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error() == Error::malformed);
}

TEST_CASE("observers can be removed") {
  Doc doc(5);
  Awareness awareness(doc, 0);
  Recorder first;
  Recorder second;
  const std::uint64_t first_id = awareness.observe(&Recorder::record, &first);
  const std::uint64_t second_id = awareness.observe(&Recorder::record, &second);
  CHECK(first_id != second_id);
  awareness.set_local_state(map_of({{"x", Any{1}}}), 0);
  CHECK(first.seen.size() == 2);
  CHECK(second.seen.size() == 2);

  awareness.unobserve(first_id);
  first.clear();
  second.clear();
  awareness.set_local_state(map_of({{"x", Any{2}}}), 0);
  CHECK(first.seen.empty());
  CHECK(second.seen.size() == 2);
  awareness.unobserve(second_id);
  awareness.unobserve(first_id);
  CHECK(awareness.state_count() == 1);
}

TEST_CASE("a client id past 32 bits round-trips") {
  const std::uint64_t large = (std::uint64_t{1} << 52) + 1;
  Doc doc(5);
  Awareness awareness(doc, 0);
  Encoder encoder;
  encoder.write_var_uint(1);
  encoder.write_var_uint(large);
  encoder.write_var_uint(3);
  encoder.write_var_string("{\"a\":1}");
  REQUIRE(awareness.apply_update(encoder.bytes(), Any{"peer"}, 0).has_value());
  REQUIRE(awareness.state_of(large) != nullptr);
  CHECK(meta_of(awareness, large).clock == 3);
  const std::expected<std::pmr::vector<byte>, Error> encoded =
      awareness.encode_update(clients_of({large}));
  REQUIRE(encoded.has_value());
  CHECK(hex_of(*encoded) == hex_of(encoder.bytes()));
}

TEST_CASE("a clock at the top of the range does not wrap") {
  Doc doc(5);
  Awareness awareness(doc, 0);
  const std::uint64_t top = max_wire_uint;
  CHECK(awareness
            .apply_update(awareness_update({{6, {top, "{\"a\":1}"}}}), Any{"peer"}, 0)
            .has_value());
  REQUIRE(awareness.state_of(6) != nullptr);
  CHECK(meta_of(awareness, 6).clock == top);

  // A later smaller clock is stale, whatever it carries.
  REQUIRE(awareness.apply_update(awareness_update({{6, {0, "{\"b\":2}"}}}), Any{"peer"}, 0)
              .has_value());
  CHECK(to_json(*awareness.state_of(6)) == "{\"a\":1}");

  // The local clock, pushed to the top by a peer's removal, saturates instead of wrapping to zero.
  REQUIRE(awareness.apply_update(awareness_update({{5, {top, "{}"}}}), Any{"peer"}, 1).has_value());
  CHECK(meta_of(awareness, 5).clock == top);
  REQUIRE(awareness.apply_update(awareness_update({{5, {top, "null"}}}), Any{"peer"}, 2)
              .has_value());
  CHECK(awareness.local_state() != nullptr);
  CHECK(meta_of(awareness, 5).clock == top);
}

TEST_CASE("hostile updates are refused without growing the awareness") {
  Doc doc(5);
  Awareness awareness(doc, 0);
  const std::size_t before = awareness.state_count();

  // A count that promises more entries than the buffer holds must not allocate for them.
  Encoder huge_count;
  huge_count.write_var_uint(std::uint64_t{1} << 33);
  const std::expected<void, Error> counted =
      awareness.apply_update(huge_count.bytes(), Any{"peer"}, 0);
  CHECK_FALSE(counted.has_value());
  CHECK(awareness.state_count() == before);

  // A state that is not JSON, and one nested past the parser's limit.
  CHECK_FALSE(
      awareness.apply_update(awareness_update({{6, {1, "{not json"}}}), Any{"peer"}, 0).has_value());
  std::string deep(40, '[');
  deep.append(40, ']');
  const std::expected<void, Error> nested =
      awareness.apply_update(awareness_update({{6, {1, deep}}}), Any{"peer"}, 0);
  REQUIRE_FALSE(nested.has_value());
  CHECK(nested.error() == Error::malformed);
  CHECK(awareness.state_of(6) == nullptr);

  // An entry whose string runs past the end of the buffer.
  Encoder truncated;
  truncated.write_var_uint(1);
  truncated.write_var_uint(6);
  truncated.write_var_uint(1);
  truncated.write_var_uint(100);
  truncated.write_var_string("{}");
  CHECK_FALSE(awareness.apply_update(truncated.bytes(), Any{"peer"}, 0).has_value());
  CHECK(awareness.state_count() == before);
}

TEST_CASE("thousands of clients apply and expire") {
  Encoder encoder;
  constexpr std::uint64_t count = 2000;
  encoder.write_var_uint(count);
  for (std::uint64_t client = 10; client < 10 + count; ++client) {
    encoder.write_var_uint(client);
    encoder.write_var_uint(1);
    encoder.write_var_string("{\"n\":1}");
  }
  Doc doc(5);
  Awareness awareness(doc, 0);
  REQUIRE(awareness.apply_update(encoder.bytes(), Any{"peer"}, 0).has_value());
  CHECK(awareness.state_count() == count + 1);
  const std::pmr::vector<std::uint64_t> removed = awareness.check_outdated(30000);
  CHECK(removed.size() == count);
  CHECK(awareness.state_count() == 1);
}
