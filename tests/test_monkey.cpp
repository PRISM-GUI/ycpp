// Monkey tests: adversarial cases through the public API only. Each test states the behaviour a
// reasonable user expects from Yjs semantics or the headers' own comments, and checks it. Where
// the right answer is genuinely unclear, the assertion is only "does not crash and the document
// stays usable".
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

// The write calls return std::expected since the depth cap; these adversarial cases deliberately
// ignore most of those results and assert on the document instead.
#pragma GCC diagnostic ignored "-Wunused-result"
#if defined(__clang__)
#pragma clang diagnostic ignored "-Wunused-value"
#endif

#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/json.hpp"
#include "ycpp/map.hpp"
#include "ycpp/state_vector.hpp"
#include "ycpp/utf8.hpp"

using namespace ycpp;

namespace {

Any nested_any(std::size_t depth) {
  Any value{std::int64_t{42}};
  for (std::size_t level = 0; level < depth; ++level) {
    std::pmr::vector<Any> items;
    items.push_back(std::move(value));
    value = Any{AnyArray{std::move(items)}};
  }
  return value;
}

// A realistic two-set update, the raw material of the corruption loops.
std::vector<byte> sample_update() {
  Doc doc(1);
  doc.map("root").set("x", Any{1});
  doc.map("root").set("y", Any{"two"});
  return doc.encode_state_as_update();
}

struct SelfUnobserve {
  Connection* conn = nullptr;
  std::size_t calls = 0;
};

void unobserve_self_update(void* context, std::span<const byte>) {
  auto& state = *static_cast<SelfUnobserve*>(context);
  ++state.calls;
  state.conn->disconnect();
}

void unobserve_self_map(void* context, std::span<const MapChange>) {
  auto& state = *static_cast<SelfUnobserve*>(context);
  ++state.calls;
  state.conn->disconnect();
}

struct Disconnector {
  Connection* victim = nullptr;
  std::size_t calls = 0;
};

void disconnect_other(void* context, std::span<const byte>) {
  auto& state = *static_cast<Disconnector*>(context);
  ++state.calls;
  state.victim->disconnect();
}

void count_update(void* context, std::span<const byte>) {
  ++*static_cast<std::size_t*>(context);
}

struct CrossMap {
  MapRef* other = nullptr;
  Connection* added = nullptr;
  std::vector<std::string>* log = nullptr;
};

void observe_other_map(void* context, std::span<const MapChange> changes) {
  auto& state = *static_cast<CrossMap*>(context);
  for (const MapChange& change : changes) {
    state.log->push_back("first:" + std::string(change.key));
  }
  if (!state.added->connected()) {
    *state.added = state.other->observe(
        [](void* context, std::span<const MapChange> changes) {
          auto* log = static_cast<std::vector<std::string>*>(context);
          for (const MapChange& change : changes) {
            log->push_back("second:" + std::string(change.key));
          }
        },
        state.log);
  }
}

struct Mutator {
  MapRef* map = nullptr;
  bool done = false;
  std::size_t calls = 0;
};

void mutate_in_callback(void* context, std::span<const MapChange>) {
  auto& state = *static_cast<Mutator*>(context);
  ++state.calls;
  if (!state.done) {
    state.done = true;
    state.map->set("echo", Any{1});
    state.map->erase("a");
  }
}

struct RemoteApply {
  Doc* self = nullptr;
  std::vector<byte> pending;
  bool done = false;
};

void apply_remote_in_callback(void* context, std::span<const byte>) {
  auto& state = *static_cast<RemoteApply*>(context);
  if (!state.done) {
    state.done = true;
    (void)state.self->apply_update(state.pending);
  }
}

struct Observation {
  Doc* doc = nullptr;
  MapRef* map = nullptr;
  std::string map_json{};
  std::string doc_json{};
  std::size_t count = 0;
  std::size_t calls = 0;
  bool local_copy_connected = false;
};

void snapshot_in_callback(void* context, std::span<const MapChange>) {
  auto& state = *static_cast<Observation*>(context);
  ++state.calls;
  MapRef local_copy = *state.map;  // destroyed at the end of this callback
  state.local_copy_connected = local_copy.connected();
  state.map_json = state.map->to_json();
  state.doc_json = state.doc->to_json("root");
  state.count = 0;
  state.map->for_each(
      [](void* context, std::string_view, const Any&) { ++*static_cast<std::size_t*>(context); },
      &state.count);
}

}

TEST_CASE("an update observer that disconnects itself is not called again") {
  Doc doc(100);
  SelfUnobserve state;
  Connection conn = doc.on_update(unobserve_self_update, &state);
  state.conn = &conn;

  doc.map("root").set("a", Any{1});
  doc.map("root").set("b", Any{2});

  CHECK_EQ(state.calls, 1u);
  CHECK_FALSE(conn.connected());
  CHECK_EQ(doc.map("root").size(), 2u);
  doc.map("root").set("c", Any{3});
  CHECK_EQ(state.calls, 1u);
}

TEST_CASE("a map observer that disconnects itself is not called again") {
  Doc doc(101);
  MapRef map = doc.map("root");
  SelfUnobserve state;
  Connection conn = map.observe(unobserve_self_map, &state);
  state.conn = &conn;

  (void)map.set("a", Any{1});
  (void)map.set("b", Any{2});

  CHECK_EQ(state.calls, 1u);
  CHECK_FALSE(conn.connected());
  CHECK_EQ(map.size(), 2u);
}

TEST_CASE("an observer removed before its turn in the same dispatch is not called") {
  Doc doc(103);
  std::size_t victim_calls = 0;
  Disconnector state;
  Connection first = doc.on_update(disconnect_other, &state);
  Connection victim = doc.on_update(count_update, &victim_calls);
  state.victim = &victim;

  doc.map("root").set("a", Any{1});
  CHECK_EQ(state.calls, 1u);
  // Every dispatch snapshots its listener array and then checks that each entry is still registered,
  // so a listener disconnected during the dispatch is skipped instead of being called with a context
  // its owner may already have freed.
  CHECK_EQ(victim_calls, 0u);
  CHECK_FALSE(victim.connected());

  doc.map("root").set("b", Any{2});
  CHECK_EQ(state.calls, 2u);
  CHECK_EQ(victim_calls, 0u);
  CHECK_EQ(doc.map("root").size(), 2u);
  (void)first;
}

TEST_CASE("an observer that observes another map inside its callback hears only later transactions") {
  Doc doc(104);
  MapRef first = doc.map("first");
  MapRef second = doc.map("second");
  std::vector<std::string> log;
  Connection added;
  CrossMap state{&second, &added, &log};
  Connection watcher = first.observe(observe_other_map, &state);

  (void)first.set("a", Any{1});
  REQUIRE_EQ(log.size(), 1u);
  CHECK_EQ(log.front(), "first:a");

  (void)second.set("b", Any{2});
  REQUIRE_EQ(log.size(), 2u);
  CHECK_EQ(log[1], "second:b");

  (void)second.set("c", Any{3});
  REQUIRE_EQ(log.size(), 3u);
  CHECK_EQ(log[2], "second:c");
  (void)watcher;
}

TEST_CASE("an observer may set and erase keys inside its own callback") {
  Doc doc(105);
  MapRef map = doc.map("root");
  Mutator state{&map};
  Connection conn = map.observe(mutate_in_callback, &state);

  (void)map.set("a", Any{1});
  // As in Yjs: the set and the erase inside the callback are two transactions, each notifying once
  // more (checked against yjs 13.6.33: 3 calls, then 4 after set b).
  CHECK_EQ(state.calls, 3u);
  CHECK(!map.contains("a"));
  CHECK(map.contains("echo"));
  CHECK_EQ(map.size(), 1u);

  (void)map.set("b", Any{2});
  CHECK_EQ(state.calls, 4u);
  CHECK_EQ(map.size(), 2u);
  (void)conn;
}

TEST_CASE("an update handler may apply another document's update mid-dispatch") {
  Doc local(106);
  Doc remote(1106);
  remote.map("root").set("remote", Any{7});
  const std::vector<byte> remote_update = remote.encode_state_as_update();

  RemoteApply state{&local, remote_update};
  Connection conn = local.on_update(apply_remote_in_callback, &state);
  local.map("root").set("local", Any{1});

  CHECK(local.map("root").contains("remote"));
  CHECK(local.map("root").contains("local"));

  CHECK(remote.apply_update(local.encode_state_as_update()).has_value());
  CHECK(local.encode_state_as_update() == remote.encode_state_as_update());
  (void)conn;
}

TEST_CASE("an observer may read the document and copy handles inside its callback") {
  Doc doc(107);
  MapRef map = doc.map("root");
  Observation state{.doc = &doc, .map = &map};
  Connection conn = map.observe(snapshot_in_callback, &state);

  (void)map.set("a", Any{1});
  CHECK_EQ(state.calls, 1u);
  CHECK(state.local_copy_connected);
  CHECK_EQ(state.count, 1u);
  CHECK_EQ(state.map_json, "{\"a\":1}");
  CHECK_EQ(state.doc_json, "{\"a\":1}");

  (void)map.set("b", Any{2});
  CHECK_EQ(state.calls, 2u);
  CHECK_EQ(state.count, 2u);
  CHECK_EQ(map.to_json(), "{\"a\":1,\"b\":2}");
  (void)conn;
}

TEST_CASE("an empty key round-trips") {
  Doc doc(108);
  MapRef map = doc.map("root");
  CHECK(!map.contains(""));

  (void)map.set("", Any{std::int64_t{5}});
  CHECK(map.contains(""));
  const auto value = map.get("");
  REQUIRE(value.has_value());
  CHECK_EQ(value->as_integer(), 5);
  CHECK_EQ(map.to_json(), "{\"\":5}");

  CHECK(map.erase(""));
  CHECK(!map.contains(""));
  CHECK_EQ(map.to_json(), "{}");
}

TEST_CASE("a 1 MB key round-trips locally and across documents") {
  const std::string big_key(1000000, 'k');
  Doc doc(109);
  MapRef map = doc.map("root");
  (void)map.set(big_key, Any{1});
  CHECK(map.contains(big_key));
  const auto value = map.get(big_key);
  REQUIRE(value.has_value());
  CHECK_EQ(value->as_integer(), 1);

  Doc peer(1091);
  REQUIRE(peer.apply_update(doc.encode_state_as_update()).has_value());
  CHECK(peer.map("root").contains(big_key));

  CHECK(map.erase(big_key));
  CHECK(!map.contains(big_key));
}

TEST_CASE("a key with an embedded NUL round-trips and stays valid JSON") {
  const std::string nul_key("a\0b", 3);
  Doc doc(110);
  MapRef map = doc.map("root");
  (void)map.set(nul_key, Any{std::int64_t{7}});
  CHECK(map.contains(nul_key));
  const auto value = map.get(nul_key);
  REQUIRE(value.has_value());
  CHECK_EQ(value->as_integer(), 7);
  // Whatever to_json emits for the NUL must still be strict JSON.
  CHECK(parse_json(map.to_json()).has_value());
  CHECK(map.erase(nul_key));
  CHECK(!map.contains(nul_key));
}

TEST_CASE("an invalid UTF-8 key never crashes and leaves both docs usable") {
  const std::string bad_key("\xff\xfe\x80", 3);
  CHECK_FALSE(utf8::is_valid(bad_key));

  Doc doc(111);
  MapRef map = doc.map("root");
  (void)map.set(bad_key, Any{1});  // refused or stored, never a crash
  if (map.contains(bad_key)) {
    const auto value = map.get(bad_key);
    CHECK(value.has_value());
  }

  Doc peer(1111);
  (void)peer.apply_update(doc.encode_state_as_update());  // the peer may refuse the update
  peer.map("root").set("ok", Any{1});
  CHECK(peer.map("root").get("ok").has_value());

  (void)map.set("good", Any{2});
  CHECK(map.get("good").has_value());
}

TEST_CASE("an emoji key round-trips locally and across documents") {
  const std::string emoji_key = "\xF0\x9F\x98\x80\xF0\x9F\x8E\x89";  // U+1F600 U+1F389
  Doc doc(112);
  MapRef map = doc.map("root");
  (void)map.set(emoji_key, Any{"wave"});
  const auto value = map.get(emoji_key);
  REQUIRE(value.has_value());
  CHECK(value->as_string() == "wave");
  CHECK_NE(map.to_json().find(emoji_key), std::string::npos);

  Doc peer(1112);
  REQUIRE(peer.apply_update(doc.encode_state_as_update()).has_value());
  CHECK(peer.map("root").contains(emoji_key));
}

TEST_CASE("the same key set 100000 times stays a single key") {
  Doc doc(113);
  MapRef map = doc.map("root");
  for (std::int64_t i = 0; i < 100000; ++i) {
    (void)map.set("k", Any{i});
  }
  CHECK_EQ(map.size(), 1u);
  const auto value = map.get("k");
  REQUIRE(value.has_value());
  CHECK_EQ(value->as_integer(), 99999);
  // Each set is one struct in Yjs; map items do not merge.
  CHECK_EQ(doc.state_vector().get(doc.client_id()), 100000u);
  CHECK(map.erase("k"));
  CHECK_EQ(map.size(), 0u);
}

TEST_CASE("10000 distinct keys then clear") {
  Doc doc(114);
  MapRef map = doc.map("root");
  for (int i = 0; i < 10000; ++i) {
    (void)map.set("key" + std::to_string(i), Any{i});
  }
  CHECK_EQ(map.size(), 10000u);
  map.clear();
  CHECK_EQ(map.size(), 0u);
  CHECK_EQ(map.to_json(), "{}");
  (void)map.set("after", Any{1});
  CHECK(map.get("after").has_value());
}

TEST_CASE("Any nested at the depth cap round-trips; past it nothing crashes") {
  Doc doc(120);
  MapRef map = doc.map("root");

  (void)map.set("at_cap", nested_any(max_any_depth));
  const auto value = map.get("at_cap");
  REQUIRE(value.has_value());
  CHECK(*value == nested_any(max_any_depth));
  (void)to_json(*value);

  (void)map.set("past_cap", nested_any(max_any_depth + 1));
  (void)map.get("past_cap");
  (void)map.to_json();
  (void)doc.encode_state_as_update();

  (void)map.set("ok", Any{1});
  CHECK(map.get("ok").has_value());

  // A peer must survive the encoded form of the past-cap value (it may refuse the update).
  Doc peer(1201);
  (void)peer.apply_update(doc.encode_state_as_update());
  peer.map("root").set("probe", Any{2});
  CHECK(peer.map("root").get("probe").has_value());
}

TEST_CASE("huge string and binary values round-trip") {
  const std::string big(1000000, 'a');
  Doc doc(121);
  MapRef map = doc.map("root");

  (void)map.set("big", Any{std::string_view(big)});
  const auto text = map.get("big");
  REQUIRE(text.has_value());
  CHECK_EQ(text->as_string().size(), big.size());
  const std::string json = map.to_json();
  CHECK(json.size() >= big.size());
  CHECK(parse_json(json).has_value());

  std::pmr::vector<byte> blob(1000000, byte{0xAB});
  (void)map.set("bin", Any{Binary{std::move(blob)}});
  const auto binary = map.get("bin");
  REQUIRE(binary.has_value());
  CHECK_EQ(binary->as_binary().size(), 1000000u);

  (void)map.set("ok", Any{1});
  CHECK(map.get("ok").has_value());
}

TEST_CASE("NaN, infinities and -0 survive a round trip and render as JSON null / 0") {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  Doc doc(130);
  MapRef map = doc.map("root");
  (void)map.set("nan", Any{nan});
  (void)map.set("inf", Any{inf});
  (void)map.set("neg_inf", Any{-inf});
  (void)map.set("neg_zero", Any{-0.0});

  const auto nan_back = map.get("nan");
  REQUIRE(nan_back.has_value());
  CHECK(nan_back->kind() == AnyKind::real);
  CHECK(std::isnan(nan_back->as_real()));
  const auto inf_back = map.get("inf");
  REQUIRE(inf_back.has_value());
  CHECK_EQ(inf_back->as_real(), inf);
  const auto neg_zero = map.get("neg_zero");
  REQUIRE(neg_zero.has_value());
  if (neg_zero->kind() == AnyKind::real) {
    CHECK_EQ(neg_zero->as_real(), 0.0);
    CHECK(std::signbit(neg_zero->as_real()));
  } else {
    // lib0 writes -0 as the integer 0 on the wire.
    CHECK_EQ(neg_zero->as_integer(), 0);
  }

  // JSON.stringify renders non-finite numbers as null and -0 as 0.
  CHECK_EQ(to_json(Any{nan}), "null");
  CHECK_EQ(to_json(Any{inf}), "null");
  CHECK_EQ(to_json(Any{-inf}), "null");
  CHECK_EQ(to_json(Any{-0.0}), "0");
  // So the map's own JSON must re-parse strictly: no NaN/Infinity literals.
  CHECK(parse_json(map.to_json()).has_value());

  Doc peer(1301);
  REQUIRE(peer.apply_update(doc.encode_state_as_update()).has_value());
  const auto peer_nan = peer.map("root").get("nan");
  REQUIRE(peer_nan.has_value());
  CHECK(std::isnan(peer_nan->as_real()));
}

TEST_CASE("int64 extremes and bigints follow lib0 wire rules") {
  Doc doc(131);
  MapRef map = doc.map("root");
  (void)map.set("max", Any{std::numeric_limits<std::int64_t>::max()});
  (void)map.set("min", Any{std::numeric_limits<std::int64_t>::min()});
  (void)map.set("bmax", Any{BigInt{std::numeric_limits<std::int64_t>::max()}});
  (void)map.set("bmin", Any{BigInt{std::numeric_limits<std::int64_t>::min()}});

  // Locally the values are stored as given.
  const auto max = map.get("max");
  REQUIRE(max.has_value());
  CHECK_EQ(max->as_integer(), std::numeric_limits<std::int64_t>::max());
  const auto bmax = map.get("bmax");
  REQUIRE(bmax.has_value());
  CHECK_EQ(bmax->kind(), AnyKind::big_int);
  CHECK_EQ(bmax->as_big_int(), std::numeric_limits<std::int64_t>::max());

  // On the wire an integer too big for 31 bits becomes a float64; a BigInt stays exact.
  Doc peer(132);
  REQUIRE(peer.apply_update(doc.encode_state_as_update()).has_value());
  const auto wire_max = peer.map("root").get("max");
  REQUIRE(wire_max.has_value());
  CHECK(wire_max->kind() == AnyKind::real);
  CHECK_EQ(wire_max->as_real(), static_cast<double>(std::numeric_limits<std::int64_t>::max()));
  const auto wire_bmax = peer.map("root").get("bmax");
  REQUIRE(wire_bmax.has_value());
  CHECK_EQ(wire_bmax->kind(), AnyKind::big_int);
  CHECK_EQ(wire_bmax->as_big_int(), std::numeric_limits<std::int64_t>::max());
  const auto wire_bmin = peer.map("root").get("bmin");
  REQUIRE(wire_bmin.has_value());
  CHECK_EQ(wire_bmin->as_big_int(), std::numeric_limits<std::int64_t>::min());
}

TEST_CASE("a binary with all 256 byte values and an empty binary round-trip") {
  std::pmr::vector<byte> all(256);
  for (int i = 0; i < 256; ++i) {
    all[static_cast<std::size_t>(i)] = static_cast<byte>(i);
  }
  Doc doc(133);
  MapRef map = doc.map("root");
  (void)map.set("all", Any{Binary{all}});
  (void)map.set("empty", Any{Binary{std::pmr::vector<byte>{}}});

  const auto value = map.get("all");
  REQUIRE(value.has_value());
  CHECK_EQ(value->as_binary().size(), 256u);
  CHECK_EQ(value->as_binary()[255], 255u);
  const auto empty = map.get("empty");
  REQUIRE(empty.has_value());
  CHECK_EQ(empty->as_binary().size(), 0u);

  Doc peer(1331);
  REQUIRE(peer.apply_update(doc.encode_state_as_update()).has_value());
  const auto peer_all = peer.map("root").get("all");
  REQUIRE(peer_all.has_value());
  CHECK_EQ(peer_all->as_binary().size(), 256u);
}

TEST_CASE("undefined, null and bool values render as JSON expects") {
  Doc doc(134);
  MapRef map = doc.map("root");
  (void)map.set("u", Any{});
  (void)map.set("n", Any{nullptr});
  (void)map.set("t", Any{true});

  CHECK_EQ(map.to_json(), "{\"n\":null,\"t\":true,\"u\":null}");
  const auto undefined = map.get("u");
  REQUIRE(undefined.has_value());
  CHECK(undefined->kind() == AnyKind::undefined);
  const auto null_value = map.get("n");
  REQUIRE(null_value.has_value());
  CHECK(null_value->kind() == AnyKind::null);
}

TEST_CASE("empty and one-byte updates are rejected and leave the doc usable") {
  Doc doc(160);
  CHECK_FALSE(doc.apply_update(std::span<const byte>{}).has_value());
  CHECK_FALSE(doc.apply_update(std::vector<byte>{0x00}).has_value());
  CHECK(doc.encode_state_as_update() == std::vector<byte>({0x00, 0x00}));
  doc.map("root").set("ok", Any{1});
  CHECK(doc.map("root").get("ok").has_value());
}

TEST_CASE("an update truncated at every byte offset is refused whole") {
  const std::vector<byte> update = sample_update();
  REQUIRE(update.size() > 4);

  for (std::size_t len = 0; len < update.size(); ++len) {
    INFO("prefix length ", len);
    Doc doc(162);
    const std::vector<byte> prefix(update.begin(), update.begin() + static_cast<std::ptrdiff_t>(len));
    // The bytes are proved well formed before any struct is applied, so a prefix is refused.
    CHECK_FALSE(doc.apply_update(prefix).has_value());
    CHECK(doc.encode_state_as_update() == std::vector<byte>({0x00, 0x00}));
    doc.map("root").set("probe", Any{1});
    CHECK(doc.map("root").get("probe").has_value());
  }

  Doc full(163);
  CHECK(full.apply_update(update).has_value());
  Doc source(1);
  source.map("root").set("x", Any{1});
  source.map("root").set("y", Any{"two"});
  CHECK_EQ(full.to_json("root"), source.to_json("root"));
}

TEST_CASE("an update with every byte flipped one at a time never breaks the receiver") {
  const std::vector<byte> update = sample_update();

  for (std::size_t i = 0; i < update.size(); ++i) {
    INFO("byte ", i);
    std::vector<byte> flipped = update;
    flipped[i] = static_cast<byte>(flipped[i] ^ 0xFF);

    Doc fresh(164);
    (void)fresh.apply_update(flipped);  // error or not, never a crash
    fresh.map("root").set("probe", Any{1});
    CHECK(fresh.map("root").get("probe").has_value());
    (void)fresh.to_json("root");
    (void)fresh.encode_state_as_update();

    Doc on_top(165);
    REQUIRE(on_top.apply_update(update).has_value());
    (void)on_top.apply_update(flipped);  // corrupt on top of a good state
    on_top.map("root").set("probe2", Any{2});
    CHECK(on_top.map("root").get("probe2").has_value());
    (void)on_top.to_json("root");
    (void)on_top.encode_state_as_update();
  }
}

TEST_CASE("concatenated updates are not a valid update but must not crash") {
  Doc a(166), b(167);
  a.map("root").set("x", Any{1});
  b.map("root").set("y", Any{2});
  const auto ua = a.encode_state_as_update();
  const auto ub = b.encode_state_as_update();

  std::vector<byte> both;
  both.insert(both.end(), ua.begin(), ua.end());
  both.insert(both.end(), ub.begin(), ub.end());
  Doc doc(168);
  (void)doc.apply_update(both);
  doc.map("root").set("probe", Any{1});
  CHECK(doc.map("root").get("probe").has_value());
  (void)doc.to_json("root");

  std::vector<byte> twice;
  twice.insert(twice.end(), ua.begin(), ua.end());
  twice.insert(twice.end(), ua.begin(), ua.end());
  Doc doc2(169);
  (void)doc2.apply_update(twice);
  doc2.map("root").set("probe", Any{1});
  CHECK(doc2.map("root").get("probe").has_value());
}

TEST_CASE("applying the same update 1000 times changes nothing after the first") {
  Doc source(170);
  source.map("root").set("x", Any{1});
  const std::vector<byte> update = source.encode_state_as_update();

  Doc doc(171);
  REQUIRE(doc.apply_update(update).has_value());
  const auto once = doc.encode_state_as_update();
  for (int i = 0; i < 1000; ++i) {
    CHECK(doc.apply_update(update).has_value());
  }
  CHECK(doc.encode_state_as_update() == once);
  CHECK_EQ(doc.to_json("root"), "{\"x\":1}");
}

TEST_CASE("updates from 200 clients converge in reverse delivery order") {
  std::vector<std::unique_ptr<Doc>> docs;
  std::vector<std::vector<byte>> updates;
  for (std::uint64_t client = 1; client <= 200; ++client) {
    docs.push_back(std::make_unique<Doc>(client));
    docs.back()->map("root").set("k" + std::to_string(client), Any{std::int64_t(client)});
    updates.push_back(docs.back()->encode_state_as_update());
  }

  Doc forward(1000), backward(1001);
  for (const auto& update : updates) {
    REQUIRE(forward.apply_update(update).has_value());
  }
  for (auto it = updates.rbegin(); it != updates.rend(); ++it) {
    REQUIRE(backward.apply_update(*it).has_value());
  }

  CHECK(forward.encode_state_as_update() == backward.encode_state_as_update());
  MapRef map = forward.map("root");
  CHECK_EQ(map.size(), 200u);
  const auto value = map.get("k137");
  REQUIRE(value.has_value());
  CHECK_EQ(value->as_integer(), 137);

  REQUIRE(docs[42]->apply_update(forward.encode_state_as_update()).has_value());
  CHECK(docs[42]->encode_state_as_update() == forward.encode_state_as_update());
}

TEST_CASE("a document applying its own state changes nothing") {
  Doc doc(189);
  doc.map("root").set("a", Any{1});
  doc.map("root").set("b", Any{"x"});
  const auto state = doc.encode_state_as_update();
  const std::uint32_t clock = doc.state_vector().get(doc.client_id());

  CHECK(doc.apply_update(state).has_value());
  CHECK(doc.encode_state_as_update() == state);
  CHECK_EQ(doc.state_vector().get(doc.client_id()), clock);
  CHECK_EQ(doc.to_json("root"), "{\"a\":1,\"b\":\"x\"}");

  doc.map("root").set("c", Any{3});
  CHECK(doc.map("root").get("c").has_value());
}

TEST_CASE("encode_state_as_update against empty, unrelated, own, future and partial state vectors") {
  Doc doc(190);
  doc.map("root").set("k", Any{1});
  doc.map("root").set("j", Any{"v"});
  const auto full = doc.encode_state_as_update();

  CHECK(doc.encode_state_as_update(StateVector{}) == full);

  Doc unrelated(999);
  unrelated.map("root").set("z", Any{1});
  CHECK(doc.encode_state_as_update(unrelated.state_vector()) == full);

  CHECK(doc.encode_state_as_update(doc.state_vector()) == std::vector<byte>({0x00, 0x00}));

  StateVector future;
  (void)future.set(doc.client_id(), 0xFFFFFFFFu);
  CHECK(doc.encode_state_as_update(future) == std::vector<byte>({0x00, 0x00}));

  StateVector partial;
  (void)partial.set(doc.client_id(), 1u);
  Doc peer(191);
  CHECK(peer.apply_update(doc.encode_state_as_update(partial)).has_value());
  // The peer claims clock 1 of this client, so only j (clock 1) is sent. A fresh peer has clock 0,
  // so j waits pending until clock 0 arrives, as in Yjs (a client's structs integrate in order).
  CHECK(!peer.map("root").contains("k"));
  CHECK(!peer.map("root").contains("j"));
  CHECK(peer.apply_update(full).has_value());
  CHECK(peer.encode_state_as_update() == full);
  CHECK_EQ(peer.to_json("root"), doc.to_json("root"));
}

TEST_CASE("a delete set that arrives before its structs deletes them when they land") {
  Encoder enc;
  enc.write_var_uint(0);    // no structs
  enc.write_var_uint(1);    // one delete-set client
  enc.write_var_uint(777);  // client 777
  enc.write_var_uint(0);    // clock 0
  enc.write_var_uint(3);    // length 3
  Doc doc(193);
  CHECK(doc.apply_update(enc.bytes()).has_value());

  Doc writer(777);
  writer.map("root").set("a", Any{1});
  writer.map("root").set("b", Any{2});
  writer.map("root").set("c", Any{3});
  CHECK(doc.apply_update(writer.encode_state_as_update()).has_value());

  // As in Yjs 13.6.33: a delete set for clocks the doc has never seen is dropped, not kept pending
  // for structs that arrive in a later update.
  CHECK_EQ(doc.to_json("root"), "{\"a\":1,\"b\":2,\"c\":3}");
  doc.map("root").set("after", Any{9});
  CHECK(doc.map("root").get("after").has_value());
}

TEST_CASE("updates declaring absurd sizes are rejected without huge allocations") {
  Doc doc(192);

  Encoder huge_count;
  huge_count.write_var_uint(0xFFFFFFFFFFFFFFFFull);  // claims ~2^64 struct clients
  CHECK_FALSE(doc.apply_update(huge_count.bytes()).has_value());

  const std::vector<byte> all_ff(64, byte{0xFF});
  CHECK_FALSE(doc.apply_update(all_ff).has_value());

  Encoder truncated;
  truncated.write_var_uint(0);  // no structs
  truncated.write_var_uint(1);  // claims one delete-set client, provides none
  CHECK_FALSE(doc.apply_update(truncated.bytes()).has_value());

  doc.map("root").set("ok", Any{1});
  CHECK(doc.map("root").get("ok").has_value());
  CHECK_EQ(doc.state_vector().size(), 1u);
}

TEST_CASE("1000 documents exchanging updates in a ring converge") {
  std::vector<std::unique_ptr<Doc>> docs;
  docs.reserve(1000);
  for (std::uint64_t i = 0; i < 1000; ++i) {
    docs.push_back(std::make_unique<Doc>(i + 1));
    docs.back()->map("root").set("k" + std::to_string(i), Any{std::int64_t(i)});
  }
  for (std::size_t i = 1; i < docs.size(); ++i) {
    REQUIRE(docs[i]->apply_update(docs[i - 1]->encode_state_as_update()).has_value());
  }
  REQUIRE(docs[0]->apply_update(docs[999]->encode_state_as_update()).has_value());
  REQUIRE(docs[500]->apply_update(docs[999]->encode_state_as_update()).has_value());

  CHECK_EQ(docs[0]->map("root").size(), 1000u);
  const auto state = docs[0]->encode_state_as_update();
  CHECK(docs[500]->encode_state_as_update() == state);
  CHECK(docs[999]->encode_state_as_update() == state);
}

TEST_CASE("two documents with the same client id editing concurrently do not crash") {
  Doc a(777), b(777);
  a.map("root").set("a", Any{1});
  b.map("root").set("b", Any{2});
  (void)a.apply_update(b.encode_state_as_update());
  (void)b.apply_update(a.encode_state_as_update());
  a.map("root").set("x", Any{3});
  b.map("root").set("y", Any{4});
  (void)a.apply_update(b.encode_state_as_update());
  (void)b.apply_update(a.encode_state_as_update());

  // Yjs leaves same-client-id concurrent edits undefined; the contract here is only that both
  // documents stay alive and usable.
  a.map("root").set("probe", Any{5});
  b.map("root").set("probe", Any{6});
  CHECK(a.map("root").get("probe").has_value());
  CHECK(b.map("root").get("probe").has_value());
  (void)a.to_json("root");
  (void)b.to_json("root");
  (void)a.encode_state_as_update();
  (void)b.encode_state_as_update();
}

TEST_CASE("sequence bounds are checked and negative slices count from the end") {
  Doc doc(180);
  const std::string list = "list";
  CHECK_EQ(doc.sequence_length(std::nullopt, list), 0u);

  std::vector<Any> three{Any{1}, Any{2}, Any{3}};
  CHECK(doc.sequence_insert(std::nullopt, list, 0, std::span<const Any>(three)));
  CHECK_EQ(doc.sequence_length(std::nullopt, list), 3u);

  std::vector<Any> one{Any{4}};
  CHECK_FALSE(doc.sequence_insert(std::nullopt, list, 5, std::span<const Any>(one)));
  CHECK(doc.sequence_insert(std::nullopt, list, 3, std::span<const Any>(one)));
  CHECK_EQ(doc.sequence_length(std::nullopt, list), 4u);

  CHECK_FALSE(doc.sequence_get(std::nullopt, list, 4).has_value());
  const auto first = doc.sequence_get(std::nullopt, list, 0);
  REQUIRE(first.has_value());
  CHECK_EQ(first->as_integer(), 1);

  CHECK_FALSE(doc.sequence_erase(std::nullopt, list, 4, 1));
  CHECK(doc.sequence_erase(std::nullopt, list, 0, 1));
  CHECK_EQ(doc.sequence_length(std::nullopt, list), 3u);

  const auto all = doc.sequence_slice(std::nullopt, list, 0, 100);
  CHECK_EQ(all.size(), 3u);
  const auto tail = doc.sequence_slice(std::nullopt, list, -2, 100);
  REQUIRE_EQ(tail.size(), 2u);
  CHECK_EQ(tail[0].as_integer(), 3);

  std::vector<Any> no_values;
  (void)doc.sequence_insert(std::nullopt, list, 0, std::span<const Any>(no_values));
  (void)doc.sequence_erase(std::nullopt, list, 0, 0);
  CHECK_EQ(doc.sequence_length(std::nullopt, list), 3u);
}

TEST_CASE("5000 inserts at scattered positions keep the sequence consistent") {
  Doc doc(181);
  std::mt19937 rng(42);
  std::size_t expected = 0;
  for (int i = 0; i < 5000; ++i) {
    const std::size_t length = doc.sequence_length(std::nullopt, "list");
    const std::size_t position = static_cast<std::size_t>(rng()) % (length + 1);
    std::vector<Any> one{Any{std::int64_t(i)}};
    CHECK(doc.sequence_insert(std::nullopt, "list", position, std::span<const Any>(one)));
    ++expected;
  }
  CHECK_EQ(doc.sequence_length(std::nullopt, "list"), expected);
  const auto all =
      doc.sequence_slice(std::nullopt, "list", 0, std::numeric_limits<std::ptrdiff_t>::max());
  CHECK_EQ(all.size(), expected);

  CHECK(doc.sequence_erase(std::nullopt, "list", 0, expected / 2));
  CHECK_EQ(doc.sequence_length(std::nullopt, "list"), expected - expected / 2);
  const auto tail =
      doc.sequence_slice(std::nullopt, "list", -3, std::numeric_limits<std::ptrdiff_t>::max());
  CHECK_EQ(tail.size(), 3u);
}

TEST_CASE("using one root name as both a map and a sequence does not corrupt the document") {
  Doc doc(182);
  doc.map("root").set("k", Any{1});
  std::vector<Any> vals{Any{std::int64_t{9}}};
  (void)doc.sequence_insert(std::nullopt, "root", 0, std::span<const Any>(vals));
  (void)doc.sequence_slice(std::nullopt, "root", 0, 10);

  doc.map("root").set("k2", Any{2});
  CHECK(doc.map("root").get("k2").has_value());
  (void)doc.to_json("root");
  (void)doc.encode_state_as_update();
  doc.map("root").set("probe", Any{3});
  CHECK(doc.map("root").get("probe").has_value());
}

TEST_CASE("a moved document keeps working at its new address") {
  if constexpr (std::is_move_constructible_v<Doc>) {
    Doc source(183);
    source.map("root").set("k", Any{1});
    Doc target = std::move(source);
    target.map("root").set("k2", Any{2});
    CHECK(target.map("root").get("k").has_value());
    CHECK_EQ(target.map("root").size(), 2u);
    CHECK_EQ(target.to_json("root"), "{\"k\":1,\"k2\":2}");
  } else {
    CHECK(true);
  }
}

// Last: if this crashes it takes the process with it, so nothing else should follow it.
TEST_CASE("a Connection that outlives its Doc is inert") {
  Connection conn;
  {
    Doc doc(184);
    conn = doc.on_update([](void*, std::span<const byte>) {}, nullptr);
    CHECK(conn.connected());
  }
  // doc.hpp: "a Connection that outlives its Doc is inert".
  CHECK_FALSE(conn.connected());
  conn.disconnect();
  CHECK_FALSE(conn.connected());
}
