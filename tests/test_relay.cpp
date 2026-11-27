// A build without the text and array features still stores and relays their items: this test only
// applies and encodes updates, so it exercises the same path in a map-only configuration and proves
// that dropping a type's reads and writes leaves the bytes alone.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/json.hpp"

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
  bytes.reserve(text.size() / 2);
  for (std::size_t index = 0; index + 1 < text.size(); index += 2) {
    bytes.push_back(static_cast<byte>(digit(text[index]) * 16 + digit(text[index + 1])));
  }
  return bytes;
}

std::string hex_of(std::span<const byte> bytes) {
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
  std::vector<byte> bytes;
};

std::vector<Delivery> deliveries(const Any& entry) {
  std::vector<Delivery> updates;
  for (const Any& update : field(entry, "updates").as_array().items) {
    const auto& pair = update.as_array().items;
    updates.push_back(Delivery{static_cast<std::size_t>(pair[0].as_integer()),
                               unhex(pair[1].as_string())});
  }
  return updates;
}

std::vector<Doc> fresh_docs(std::uint64_t first_client, std::size_t peers, bool gc) {
  std::vector<Doc> docs;
  for (std::size_t peer = 0; peer < peers; ++peer) {
    docs.emplace_back(first_client + peer, gc);
  }
  return docs;
}

struct RelayCount {
  std::size_t states = 0;
  std::size_t peers = 0;
};

void relay_every_delivery(std::vector<Doc>& docs, const std::vector<Delivery>& updates) {
  for (const Delivery& update : updates) {
    REQUIRE(docs[update.peer].apply_update(update.bytes).has_value());
  }
}

// The generators record their expectations after one last exchange, so the replay has to run it too.
// A pairwise state-vector exchange is what Yjs keeps: a full-state broadcast would re-split an item
// where a diff update starts in the middle of one, and the bytes would differ even though the text
// would not.
void exchange_states(std::vector<Doc>& docs) {
  for (Doc& document : docs) {
    for (Doc& peer : docs) {
      (void)peer.apply_update(document.encode_state_as_update(peer.state_vector()));
    }
  }
}

void broadcast_states(std::vector<Doc>& docs, int rounds) {
  for (int round = 0; round < rounds; ++round) {
    std::vector<std::vector<byte>> states;
    for (Doc& doc : docs) {
      states.push_back(doc.encode_state_as_update());
    }
    for (Doc& doc : docs) {
      for (const std::vector<byte>& state : states) {
        (void)doc.apply_update(state);
      }
    }
  }
}

}  // namespace

// tests/differential/gen_text_sessions.mjs: the bytes of every text session, applied and encoded back
// without ever holding a TextRef.
TEST_CASE("text session updates relay to yjs state") {
  const auto parsed = parse_json(read_fixture(std::string(TEST_FIXTURE_DIR) + "/text_sessions.json"));
  REQUIRE(parsed.has_value());

  RelayCount count;
  for (const Any& entry : field(*parsed, "sessions").as_array().items) {
    const std::size_t peers = field(entry, "finals").as_array().items.size();
    const bool gc = field(entry, "gc").as_bool();
    std::vector<Doc> docs = fresh_docs(900, peers, gc);
    relay_every_delivery(docs, deliveries(entry));
    exchange_states(docs);

    const std::vector<byte> expected = unhex(field(entry, "state").as_string());
    const auto& overrides = field(entry, "peer_states").as_map().entries;
    for (std::size_t peer = 0; peer < docs.size(); ++peer) {
      // A peer whose replay state differs from the first one records its own bytes.
      std::vector<byte> wanted = expected;
      for (const auto& override : overrides) {
        if (static_cast<std::size_t>(std::stoul(override.first.c_str())) == peer) {
          wanted = unhex(override.second.as_string());
        }
      }
      if (hex_of(docs[peer].encode_state_as_update()) != hex_of(wanted)) {
        MESSAGE("session " << field(entry, "seed").as_integer() << " peer " << peer
                           << " does not reproduce yjs's bytes");
      } else {
        ++count.states;
      }
      ++count.peers;
    }
  }
  MESSAGE(count.states << "/" << count.peers
                       << " relayed text sessions reproduce yjs state byte for byte");
  CHECK_EQ(count.states, count.peers);
}

// tests/differential/gen_array_sessions.mjs: the same relay for nested types, arrays and maps alike,
// so a build with neither feature still forwards them untouched.
TEST_CASE("array session updates relay to yjs state") {
  const auto parsed =
      parse_json(read_fixture(std::string(TEST_FIXTURE_DIR) + "/array_sessions.json"));
  REQUIRE(parsed.has_value());

  RelayCount count;
  for (const Any& entry : field(*parsed, "sessions").as_array().items) {
    const std::size_t peers = static_cast<std::size_t>(field(entry, "peers").as_integer());
    const bool gc = field(entry, "gc").as_bool();
    std::vector<Doc> docs = fresh_docs(700, peers, gc);
    relay_every_delivery(docs, deliveries(entry));
    broadcast_states(docs, 2);

    const std::vector<byte> expected = unhex(field(entry, "state").as_string());
    for (Doc& doc : docs) {
      if (hex_of(doc.encode_state_as_update()) == hex_of(expected)) {
        ++count.states;
      }
      ++count.peers;
    }
  }
  MESSAGE(count.states << "/" << count.peers
                       << " relayed array sessions reproduce yjs state byte for byte");
  CHECK_EQ(count.states, count.peers);
}
