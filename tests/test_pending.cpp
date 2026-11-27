// tests/differential/gen_pending_sessions.mjs: random multi-peer Yjs sessions whose updates are
// delivered in a random order, to random peers, with random duplicates. ycpp must end on exactly the
// bytes Yjs encodes after applying the same sequence, which is where the pending-struct,
// pending-delete and Skip paths are exercised.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include <doctest.h>

#include "ycpp/any.hpp"
#include "ycpp/array.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/map.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/json.hpp"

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

std::vector<byte> decode_hex(std::string_view text) {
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

std::string encode_hex(std::span<const byte> bytes) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string text;
  text.reserve(bytes.size() * 2);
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

struct Delivery {
  std::size_t peer = 0;
  std::vector<byte> update;
};

struct Session {
  std::uint64_t seed = 0;
  bool gc = true;
  std::size_t peers = 0;
  std::vector<Delivery> sequence;
  std::vector<std::string> finals;
};

std::vector<Session> load_sessions(std::size_t expected = 6) {
  const std::string text =
      read_text_file(std::string(TEST_FIXTURE_DIR) + "/pending.json");
  const auto parsed = parse_json(text);
  REQUIRE(parsed.has_value());
  std::vector<Session> sessions;
  for (const Any& entry : field(*parsed, "sessions").as_array().items) {
    Session session;
    session.seed = static_cast<std::uint64_t>(field(entry, "seed").as_integer());
    session.gc = field(entry, "gc").as_bool();
    session.peers = static_cast<std::size_t>(field(entry, "peers").as_integer());
    for (const Any& delivery : field(entry, "sequence").as_array().items) {
      const auto& pair = delivery.as_array().items;
      REQUIRE_EQ(pair.size(), 2u);
      session.sequence.push_back(
          Delivery{static_cast<std::size_t>(pair[0].as_integer()), decode_hex(pair[1].as_string())});
    }
    for (const Any& final_state : field(entry, "finals").as_array().items) {
      session.finals.emplace_back(final_state.as_string());
    }
    sessions.push_back(std::move(session));
  }
  REQUIRE_EQ(sessions.size(), expected);
  return sessions;
}

}  // namespace

TEST_CASE("shuffled updates with duplicates reproduce yjs state bytes") {
  const std::vector<Session> sessions = load_sessions();
  std::size_t deliveries = 0;
  for (const Session& session : sessions) {
    CAPTURE(session.seed);
    std::vector<Doc> docs;
    for (std::size_t peer = 0; peer < session.peers; ++peer) {
      docs.emplace_back(700 + peer, session.gc);
    }
    for (const Delivery& delivery : session.sequence) {
      REQUIRE(docs[delivery.peer].apply_update(delivery.update).has_value());
      ++deliveries;
    }
    for (std::size_t peer = 0; peer < session.peers; ++peer) {
      CAPTURE(peer);
      CHECK_EQ(encode_hex(docs[peer].encode_state_as_update()), session.finals[peer]);
    }
  }
  MESSAGE(deliveries << " deliveries over " << sessions.size() << " sessions");
}

TEST_CASE("applying the same update twice changes nothing") {
  const std::vector<Session> sessions = load_sessions();
  for (const Session& session : sessions) {
    CAPTURE(session.seed);
    std::vector<Doc> docs;
    for (std::size_t peer = 0; peer < session.peers; ++peer) {
      docs.emplace_back(700 + peer, session.gc);
    }
    for (const Delivery& delivery : session.sequence) {
      REQUIRE(docs[delivery.peer].apply_update(delivery.update).has_value());
      const std::vector<byte> once = docs[delivery.peer].encode_state_as_update();
      REQUIRE(docs[delivery.peer].apply_update(delivery.update).has_value());
      CHECK(docs[delivery.peer].encode_state_as_update() == once);
    }
    for (std::size_t peer = 0; peer < session.peers; ++peer) {
      CHECK_EQ(encode_hex(docs[peer].encode_state_as_update()), session.finals[peer]);
    }
  }
}

// Smallest failing case from tests/differential/gen_pending_sessions.mjs (session seed 5, peer 2):
// a state update from client 702, then a one-struct update of the same client. Yjs encodes
// ...88be0500... where ycpp writes ...a8be0500..., a difference of 32 in that varint.
TEST_CASE("a pending struct from a third client keeps yjs's bytes") {
  const std::string big =
      "010cbe0500280104726f6f74026b31017d3e06010474657874066974616c6963047472756584be0501015a"
      "86be0502066974616c6963046e756c6ca8be0500017d0146be050104626f6c640474727565c4be0505be0501"
      "0668656c6c6f20c6be050bbe050104626f6c64046e756c6cc4be0505be05060974686520717569636bc4be0515"
      "be05060b2062726f776e20666f7820280104726f6f74026b30017d9d01c4be0515be0516015a01be05010001";
  const std::string small = "0101bc0501a8be0521017d0801be05012101";
  Doc doc(702, false);
  REQUIRE(doc.apply_update(decode_hex(big)).has_value());
  REQUIRE(doc.apply_update(decode_hex(small)).has_value());
  CHECK_EQ(encode_hex(doc.encode_state_as_update()),
           "020cbe0500280104726f6f74026b31017d3e06010474657874066974616c6963047472756584be0501015a"
           "86be0502066974616c6963046e756c6c88be0500017d0146be050104626f6c640474727565c4be0505be0501"
           "0668656c6c6f20c6be050bbe050104626f6c64046e756c6cc4be0505be05060974686520717569636bc4be0515"
           "be05060b2062726f776e20666f7820280104726f6f74026b30017d9d01c4be0515be0516015a01bc050188be0521"
           "017d0801be050200012101");
}

// tests/differential/gen_pending_big_client.mjs: the sessions of pending.json with client ids 1,
// 2^32 + 1 and 2^32 + 2. Yjs allows clients up to 2^53, and a sort key that packs the client into
// 32 bits folds the last two onto clients 1 and 2, so the pending runs merge in the wrong order.
TEST_CASE("pending structs from clients past 2^32 keep yjs's bytes") {
  const std::string text =
      read_text_file(std::string(TEST_FIXTURE_DIR) + "/pending_big_client.json");
  const auto parsed = parse_json(text);
  REQUIRE(parsed.has_value());
  std::vector<std::uint64_t> clients;
  for (const Any& client : field(*parsed, "clients").as_array().items) {
    clients.push_back(static_cast<std::uint64_t>(client.as_integer()));
  }
  REQUIRE_EQ(clients.size(), 3u);
  for (const Any& entry : field(*parsed, "sessions").as_array().items) {
    CAPTURE(static_cast<std::uint64_t>(field(entry, "seed").as_integer()));
    std::vector<Doc> docs;
    for (const std::uint64_t client : clients) {
      docs.emplace_back(client, false);
    }
    for (const Any& delivery : field(entry, "sequence").as_array().items) {
      const auto& pair = delivery.as_array().items;
      REQUIRE_EQ(pair.size(), 2u);
      const std::size_t peer = static_cast<std::size_t>(pair[0].as_integer());
      REQUIRE(docs[peer].apply_update(decode_hex(pair[1].as_string())).has_value());
    }
    std::size_t peer = 0;
    for (const Any& final_state : field(entry, "finals").as_array().items) {
      CAPTURE(peer);
      CHECK_EQ(encode_hex(docs[peer].encode_state_as_update()),
               std::string(final_state.as_string()));
      ++peer;
    }
  }
}

// A large pending set blocked on one client, then a stream of updates from another: the retry gate
// reads the (client, clock) the pending runs wait for, so unrelated integrations do not walk them.
// A global "anything integrated" flag rescans the whole set 20 000 times (quadratic).
TEST_CASE("unrelated updates do not rescan a large pending set") {
  constexpr std::int64_t pending_count = 20000;
  std::vector<byte> tail;
  {
    // A map keeps one struct per key: adjacent map items never merge, so the pending set stays large
    // instead of collapsing into one long content run.
    Doc source(100, false);
    {
      const Doc::TransactionGuard guard = source.transact();
      MapRef blocked = source.map("blocked");
      for (std::int64_t index = 0; index < pending_count; ++index) {
        REQUIRE(blocked.set("k" + std::to_string(index), Any{index}).has_value());
      }
    }
    StateVector after_root;
    after_root.set(100, 1);
    tail = source.encode_state_as_update(after_root);
  }
  Doc doc(1, false);
  REQUIRE(doc.apply_update(tail).has_value());

  std::vector<std::vector<byte>> stream;
  Doc writer(200, false);
  writer.on_update(
      [](void* context, std::span<const byte> update) {
        static_cast<std::vector<std::vector<byte>>*>(context)->emplace_back(update.begin(),
                                                                           update.end());
      },
      &stream);
  MapRef root = writer.map("root");
  for (std::int64_t index = 0; index < pending_count; ++index) {
    REQUIRE(root.set("k" + std::to_string(index), Any{index}).has_value());
  }
  const auto started = std::chrono::steady_clock::now();
  for (const std::vector<byte>& update : stream) {
    REQUIRE(doc.apply_update(update).has_value());
  }
  const double seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  MESSAGE(stream.size() << " unrelated updates applied in " << seconds << " s");
  CHECK_LT(seconds, 1.0);
}

// One update carrying 50 000 pending delete ranges over 50 000 clients: a sorted insert per range
// costs O(N^2) moves, while appending the ranges and building the set once is a single sort.
TEST_CASE("a large pending delete set stays linear") {
  constexpr std::uint64_t clients = 50000;
  Encoder encoder;
  encoder.write_var_uint(0);
  encoder.write_var_uint(clients);
  for (std::uint64_t index = 0; index < clients; ++index) {
    encoder.write_var_uint(1000 + clients - index);
    encoder.write_var_uint(1);
    encoder.write_var_uint(0);
    encoder.write_var_uint(1);
  }
  Doc doc(1, false);
  const auto started = std::chrono::steady_clock::now();
  REQUIRE(doc.apply_update(encoder.bytes()).has_value());
  const double seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  MESSAGE(clients << " pending delete ranges applied in " << seconds << " s");
  CHECK_LT(seconds, 1.0);
}

// Minimised fuzzer input (6 bytes): a delete set for the document's own client, for clocks it has
// not written yet. Yjs behaves the same way - the live document keeps the value it wrote at those
// clocks, while a copy fed its own encoding deletes it - so this pins the behaviour, it is not a bug.
TEST_CASE("a pending delete for the local client behaves like yjs") {
  Doc doc(1, false);
  REQUIRE(doc.apply_update(decode_hex("000101010008")).has_value());
  MapRef root = doc.map("root");
  REQUIRE(root.set("probe", Any{1}).has_value());
  CHECK_EQ(doc.to_json("root"), R"({"probe":1})");

  Doc copy(2, false);
  REQUIRE(copy.apply_update(doc.encode_state_as_update()).has_value());
  CHECK_EQ(copy.to_json("root"), "{}");
}
