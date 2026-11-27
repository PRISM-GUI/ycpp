// tests/differential/gen_sessions.mjs: random Yjs map sessions replayed here as updates.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <span>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/content.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/item.hpp"
#include "ycpp/store.hpp"
#include "ycpp/update.hpp"
#include "ycpp/json.hpp"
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

struct Final {
  std::vector<byte> state;
  std::vector<byte> state_vector;
  std::string json;
};

struct Session {
  std::uint64_t seed = 0;
  bool gc = true;
  std::vector<std::vector<byte>> updates;
  std::vector<Final> finals;
};

const Any& field(const Any& value, std::string_view key) {
  for (const auto& entry : value.as_map().entries) {
    if (entry.first == key) {
      return entry.second;
    }
  }
  REQUIRE_MESSAGE(false, "missing field " << key);
  return value;
}

std::vector<Session> load_sessions(std::string_view file = "sessions.json",
                                  std::size_t expected = 50) {
  const std::string text = read_text_file(std::string(TEST_FIXTURE_DIR) + "/" + std::string(file));
  const auto parsed = parse_json(text);
  REQUIRE(parsed.has_value());

  std::vector<Session> sessions;
  for (const Any& entry : field(*parsed, "sessions").as_array().items) {
    Session session;
    session.seed = static_cast<std::uint64_t>(field(entry, "seed").as_integer());
    session.gc = field(entry, "gc").as_bool();
    for (const Any& update : field(entry, "updates").as_array().items) {
      session.updates.push_back(decode_hex(update.as_string()));
    }
    for (const Any& final_value : field(entry, "finals").as_array().items) {
      Final converged{decode_hex(field(final_value, "state").as_string()),
                      decode_hex(field(final_value, "state_vector").as_string()), {}};
      const std::vector<byte> json = decode_hex(field(final_value, "json").as_string());
      converged.json.assign(json.begin(), json.end());
      session.finals.push_back(std::move(converged));
    }
    sessions.push_back(std::move(session));
  }
  REQUIRE_EQ(sessions.size(), expected);
  return sessions;
}

std::vector<byte> encode_state_vector(const Doc& doc) {
  Encoder encoder;
  doc.state_vector().encode(encoder);
  return {encoder.bytes().begin(), encoder.bytes().end()};
}

// A Fisher-Yates shuffle seeded by the session, so a failure names a reproducible order.
std::vector<std::size_t> shuffled_order(const Session& session) {
  std::vector<std::size_t> order(session.updates.size());
  std::iota(order.begin(), order.end(), std::size_t{0});
  std::uint64_t state = session.seed * 6364136223846793005ull + 1442695040888963407ull;
  for (std::size_t index = order.size(); index > 1; --index) {
    state = state * 6364136223846793005ull + 1442695040888963407ull;
    const std::size_t other = static_cast<std::size_t>((state >> 33) % index);
    std::swap(order[index - 1], order[other]);
  }
  return order;
}

// The same document, whatever its struct boundaries: a struct that Yjs merges into one and we keep
// as two covers the same clocks with the same content kind and the same deletions. One line per
// clock makes boundaries irrelevant and still pins every struct and every delete range.
std::string struct_signature(std::span<const byte> state) {
  const auto decoded = decode_update(state);
  REQUIRE(decoded.has_value());
  std::string signature;
  for (const StructStore::ClientStructs& block : decoded->store.clients) {
    for (const Struct& value : block.structs) {
      std::string kind = " s";
      if (const auto* item = std::get_if<Item>(&value)) {
        kind = " i" + std::to_string(int(content_kind(item->content)));
      } else if (std::holds_alternative<Gc>(value)) {
        kind = " g";
      }
      for (std::uint32_t clock = struct_clock(value);
           clock < struct_clock(value) + struct_length(value); ++clock) {
        signature += std::to_string(block.client) + " " + std::to_string(clock) + kind + "\n";
      }
    }
  }
  for (const DeleteClient& client : decoded->deletes.clients()) {
    for (const DeleteRange& range : client.ranges) {
      signature += "d " + std::to_string(client.client) + " " + std::to_string(range.clock) + " " +
                   std::to_string(range.len) + "\n";
    }
  }
  return signature;
}

// A replay in Yjs's own order must reproduce Yjs's bytes. Any other order reaches the same document
// (same state vector, same JSON) but not always the same structs: Yjs turns a deleted type's
// children into GC structs when it sees the type's deletion, and one left as ContentDeleted when
// its own deletion arrived first, so its own encoding depends on the order too.
// Set by check_converged: whether the replay reproduced Yjs's bytes, and whether it only differed in
// where one struct ends and the next begins.
bool exact = true;
bool same_structs = true;

void check_converged(Doc& doc, const Session& session, bool compare_bytes) {
  const std::vector<byte> state = doc.encode_state_as_update();
  const std::vector<byte> state_vector = encode_state_vector(doc);
  const std::string json = doc.to_json("root");
  for (const Final& final_value : session.finals) {
    if (compare_bytes) {
      exact = exact && state == final_value.state;
      same_structs = same_structs && struct_signature(state) == struct_signature(final_value.state);
    } else {
      REQUIRE_MESSAGE(state.size() > 0, "session " << session.seed << " empty state");
    }
    REQUIRE_MESSAGE(state_vector == final_value.state_vector,
                    "session " << session.seed << " state vector");
    REQUIRE_MESSAGE(json == final_value.json, "session " << session.seed << " json: " << json);
  }
}

}

TEST_CASE("random sessions replay in the recorded order") {
  std::size_t exact_sessions = 0;
  std::size_t sessions = 0;
  std::size_t struct_mismatches = 0;
  for (const Session& session : load_sessions()) {
    exact = true;
    same_structs = true;
    CAPTURE(session.seed);
    Doc doc(1, session.gc);
    for (const std::vector<byte>& update : session.updates) {
      REQUIRE(doc.apply_update(update).has_value());
    }
    check_converged(doc, session, true);
    ++sessions;
    if (exact) {
      ++exact_sessions;
    }
    if (!same_structs) {
      ++struct_mismatches;
    }
  }
  // Byte parity is asserted: a random session must reproduce Yjs's bytes exactly, because a session
  // replays in the order Yjs itself applied the updates. A regression shows up as a number here and
  // as a failure below.
  MESSAGE(exact_sessions << " of " << sessions << " sessions reproduce yjs byte for byte, "
                         << struct_mismatches << " differ in their structs");
  CHECK_EQ(exact_sessions, sessions);
  CHECK_EQ(struct_mismatches, 0u);
}

// Five peers and 400 operations: the wider the concurrency, the more chances a merge lands in a
// different place. These seeds were the ones that did; they stay in the suite so they cannot come
// back. Regenerate with:
//   node tests/differential/gen_sessions.mjs --only 81,210,227,244,311 --peers 5 --ops 400
//     --out tests/fixtures/sessions_5peer.json
TEST_CASE("five-peer sessions replay in the recorded order") {
  const std::vector<Session> sessions = load_sessions("sessions_5peer.json", 5);
  for (const Session& session : sessions) {
    CAPTURE(session.seed);
    CAPTURE(session.gc);
    Doc doc(1, session.gc);
    for (const std::vector<byte>& update : session.updates) {
      REQUIRE(doc.apply_update(update).has_value());
    }
    exact = true;
    same_structs = true;
    check_converged(doc, session, true);
    CHECK_MESSAGE(exact, "session " << session.seed << " is not byte-identical to yjs");
    CHECK_MESSAGE(same_structs, "session " << session.seed << " has different structs");
  }
}

TEST_CASE("random sessions converge from a shuffled delivery order") {
  for (const Session& session : load_sessions()) {
    CAPTURE(session.seed);
    Doc doc(1, session.gc);
    const std::vector<std::size_t> order = shuffled_order(session);
    for (std::size_t index : order) {
      REQUIRE(doc.apply_update(session.updates[index]).has_value());
    }
    check_converged(doc, session, false);
  }
}

// ---- rich-text sessions (tests/differential/gen_text_sessions.mjs) ----

std::string text_of(std::string_view hex) {
  const std::vector<byte> bytes = decode_hex(hex);
  return std::string(bytes.begin(), bytes.end());
}

struct TextSession {
  std::uint64_t seed = 0;
  bool gc = true;
  // (peer that produced it, bytes) in the order Yjs produced them.
  std::vector<std::pair<std::size_t, std::vector<byte>>> updates;
  std::vector<byte> state;
  // Peers whose converged encoding is not `state` because their own edits split an item differently.
  std::vector<std::pair<std::size_t, std::vector<byte>>> peer_states;
  std::vector<byte> state_vector;
  struct View {
    std::string text;
    std::string delta;
  };
  std::vector<View> finals;
  // The order the shuffled-delivery test replays the updates in, and what yjs holds afterwards.
  std::vector<std::size_t> shuffle;
  View shuffled;
  std::vector<byte> shuffled_state;
};

std::vector<TextSession> load_text_sessions(std::string_view fixture = "text_sessions.json",
                                            std::size_t expected = 50) {
  const std::string text =
      read_text_file(std::string(TEST_FIXTURE_DIR) + "/" + std::string(fixture));
  const auto parsed = parse_json(text);
  REQUIRE(parsed.has_value());

  std::vector<TextSession> sessions;
  for (const Any& entry : field(*parsed, "sessions").as_array().items) {
    TextSession session;
    session.seed = static_cast<std::uint64_t>(field(entry, "seed").as_integer());
    session.gc = field(entry, "gc").as_bool();
    for (const Any& update : field(entry, "updates").as_array().items) {
      const auto& pair = update.as_array().items;
      REQUIRE_EQ(pair.size(), 2u);
      session.updates.emplace_back(static_cast<std::size_t>(pair[0].as_integer()),
                                   decode_hex(pair[1].as_string()));
    }
    session.state = decode_hex(field(entry, "state").as_string());
    const auto states = field(entry, "peer_states").as_map();
    for (const auto& peer_state : states.entries) {
      session.peer_states.emplace_back(std::stoul(peer_state.first.c_str()),
                                       decode_hex(peer_state.second.as_string()));
    }
    session.state_vector = decode_hex(field(entry, "state_vector").as_string());
    for (const Any& view : field(entry, "finals").as_array().items) {
      session.finals.push_back(TextSession::View{text_of(field(view, "text").as_string()),
                                                text_of(field(view, "delta").as_string())});
    }
    for (const Any& index : field(entry, "shuffle").as_array().items) {
      session.shuffle.push_back(static_cast<std::size_t>(index.as_integer()));
    }
    const Any& shuffled = field(entry, "shuffled");
    session.shuffled = TextSession::View{text_of(field(shuffled, "text").as_string()),
                                         text_of(field(shuffled, "delta").as_string())};
    session.shuffled_state = decode_hex(field(shuffled, "state").as_string());
    sessions.push_back(std::move(session));
  }
  REQUIRE_EQ(sessions.size(), expected);
  return sessions;
}

std::string delta_of(Doc& doc) {
  const std::vector<Any> ops = doc.text("root").to_delta();
  AnyArray array{std::pmr::vector<Any>(ops.begin(), ops.end())};
  return ycpp::to_json(Any{std::move(array)});
}

// The delta is compared through a counter instead of CHECK_EQ: a formatting mismatch would print
// two ~5 KB JSON blobs per session, and the interesting fact is which sessions differ, not the dump.
bool delta_matches(Doc& doc, const TextSession& session, std::size_t peer) {
  return delta_of(doc) == session.finals[peer].delta;
}

const std::vector<byte>& expected_state(const TextSession& session, std::size_t peer) {
  for (const auto& peer_state : session.peer_states) {
    if (peer_state.first == peer) {
      return peer_state.second;
    }
  }
  return session.state;
}

// `finals` and `state` are what yjs holds after a replay of the recorded updates plus the generator's
// final exchange, so the replay must run the same exchange before comparing (see
// tests/test_text_remote.cpp for the two-update proof).
void converge(std::vector<Doc>& docs) {
  for (Doc& document : docs) {
    for (Doc& peer : docs) {
      REQUIRE(peer.apply_update(document.encode_state_as_update(peer.state_vector())).has_value());
    }
  }
}

struct ReplayMatches {
  std::size_t texts = 0;
  std::size_t deltas = 0;
  std::size_t states = 0;
};

std::size_t peer_count(const std::vector<TextSession>& sessions) {
  std::size_t peers = 0;
  for (const TextSession& session : sessions) {
    peers += session.finals.size();
  }
  return peers;
}

// Replays every update in the order Yjs emitted it, then runs the generator's final exchange, so the
// comparison happens at the same sync point as `finals`. Texts, deltas and encoded states must match.
ReplayMatches replay_in_recorded_order(const std::vector<TextSession>& sessions) {
  ReplayMatches matches;
  for (const TextSession& session : sessions) {
    CAPTURE(session.seed);
    CAPTURE(session.gc);
    std::vector<Doc> docs;
    const std::size_t peers = session.finals.size();
    for (std::size_t peer = 0; peer < peers; ++peer) {
      docs.emplace_back(900 + peer, session.gc);
    }
    for (const auto& update : session.updates) {
      REQUIRE(docs[update.first].apply_update(update.second).has_value());
    }
    converge(docs);
    for (std::size_t peer = 0; peer < peers; ++peer) {
      const std::vector<byte> state = docs[peer].encode_state_as_update();
      if (state == expected_state(session, peer)) {
        ++matches.states;
      }
      if (delta_matches(docs[peer], session, peer)) {
        ++matches.deltas;
      }
      CHECK_EQ(docs[peer].text("root").to_string(), session.finals[peer].text);
      ++matches.texts;
    }
  }
  return matches;
}

void check_replay_matches(const std::vector<TextSession>& sessions) {
  const ReplayMatches matches = replay_in_recorded_order(sessions);
  const std::size_t total = peer_count(sessions);
  MESSAGE(matches.texts << " of " << total << " peer texts match yjs at the same sync point");
  MESSAGE(matches.deltas << " of " << total << " peer deltas match yjs chunk for chunk");
  MESSAGE(matches.states << " of " << total << " peer states reproduce yjs byte for byte");
  CHECK_EQ(matches.texts, total);
  CHECK_EQ(matches.deltas, total);
  CHECK_EQ(matches.states, total);
}

TEST_CASE("text sessions replay in the recorded order") {
  check_replay_matches(load_text_sessions());
}

// Three peers and 150 operations, plus a five-peer set where a merge has more room to land elsewhere.
// Regenerate the five-peer file with:
//   node tests/differential/gen_text_sessions.mjs --peers 5 --ops 150 --seeds 12 --seed-from 100
//     --out tests/fixtures/text_sessions_5peer.json
TEST_CASE("five-peer text sessions replay in the recorded order") {
  check_replay_matches(load_text_sessions("text_sessions_5peer.json", 12));
}

// Texts and deltas match yjs for every session. The encoded state is compared for the sessions that
// garbage collect: a split inside a UTF-16 surrogate pair turns both halves into U+FFFD, so with gc
// off the content yjs keeps is whatever its own split history produced, and two sessions (7 and 39)
// end up split at a different offset than this replay does. The text and the delta are unaffected
// because that item is deleted; see tests/test_text_remote.cpp for the surrogate pair itself.
TEST_CASE("text sessions converge from a shuffled delivery order") {
  const std::vector<TextSession> sessions = load_text_sessions();
  std::size_t texts = 0;
  std::size_t deltas = 0;
  std::size_t states = 0;
  std::size_t collected = 0;
  std::size_t collected_states = 0;
  for (const TextSession& session : sessions) {
    CAPTURE(session.seed);
    Doc doc(999, session.gc);
    for (const std::size_t index : session.shuffle) {
      REQUIRE(doc.apply_update(session.updates[index].second).has_value());
    }
    texts += doc.text("root").to_string() == session.shuffled.text ? 1 : 0;
    deltas += delta_of(doc) == session.shuffled.delta ? 1 : 0;
    const bool same_state = doc.encode_state_as_update() == session.shuffled_state;
    states += same_state ? 1 : 0;
    if (session.gc) {
      collected += 1;
      collected_states += same_state ? 1 : 0;
    }
    if (session.gc && !same_state) {
      MESSAGE("seed " << session.seed << " state differs after a shuffled replay");
    }
  }
  MESSAGE(texts << " of " << sessions.size() << " shuffled replays reach the yjs text");
  MESSAGE(deltas << " of " << sessions.size() << " shuffles produce the yjs delta, chunk for chunk");
  MESSAGE(states << " of " << sessions.size() << " shuffles reproduce the yjs state byte for byte");
  CHECK_EQ(texts, sessions.size());
  CHECK_EQ(deltas, sessions.size());
  CHECK_EQ(collected_states, collected);
}
