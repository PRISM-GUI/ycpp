// yjs/src/utils/encoding.js applyUpdate around the observer dispatch of src/doc.cpp.
// A write made by an observer while a remote update is being applied is a local change: it is in
// the document, it is in encode_state_as_update(), and it reaches the peer with the next exchange.
// The properties pinned here are the ones python/bench/observe_race.py measures: every document is
// self-consistent, and one full exchange of encode_state_as_update() makes the documents agree.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "ycpp/doc.hpp"
#include "ycpp/map.hpp"

using namespace ycpp;

namespace {

struct WriteBack {
  MapRef map;
  int calls = 0;
  int plain_calls = 0;
};

bool plain_key(std::string_view key) {
  return !key.empty() && key.front() == 'k' && key.substr(0, 9) != "observed-";
}

void write_back(void* raw, std::span<const MapChange> changes) {
  auto* state = static_cast<WriteBack*>(raw);
  ++state->calls;
  for (const MapChange& change : changes) {
    if (change.action == MapAction::removed || !plain_key(change.key)) {
      continue;
    }
    ++state->plain_calls;
    const auto written = state->map.set("observed-" + std::string(change.key), Any{"seen"});
    (void)written;
  }
}

std::string contents(Doc& doc, std::string_view root) {
  return doc.to_json(root);
}

std::vector<byte> full_update(Doc& doc) { return doc.encode_state_as_update(); }

Doc copy_by_update(std::uint64_t client_id, Doc& source, std::string_view root) {
  Doc copy(client_id);
  const std::vector<byte> update = source.encode_state_as_update();
  const auto applied = copy.apply_update(update);
  REQUIRE(applied.has_value());
  (void)copy.map(root);
  return copy;
}

void exchange(std::vector<Doc*>& docs, std::string_view /*root*/) {
  std::vector<std::vector<byte>> updates;
  updates.reserve(docs.size());
  for (Doc* doc : docs) {
    updates.push_back(full_update(*doc));
  }
  for (Doc* doc : docs) {
    for (const std::vector<byte>& update : updates) {
      const auto applied = doc->apply_update(update);
      REQUIRE(applied.has_value());
    }
  }
}

}

TEST_CASE("an observer write during apply_update is local to that document") {
  constexpr std::string_view root = "root";
  Doc remote(11);
  MapRef remote_map = remote.map(root);
  (void)remote_map.set("k", Any{"from-remote"});

  Doc local(12);
  MapRef local_map = local.map(root);
  WriteBack back{local_map};
  const Connection connection = local_map.observe(write_back, &back);

  const auto applied = local.apply_update(remote.encode_state_as_update());
  REQUIRE(applied.has_value());

  CHECK_EQ(back.plain_calls, 1);
  CHECK_EQ(contents(local, root), R"({"k":"from-remote","observed-k":"seen"})");
  CHECK_EQ(contents(remote, root), R"({"k":"from-remote"})");

  // Both documents reproduce themselves from their own encoding, observer write included.
  Doc local_copy = copy_by_update(91, local, root);
  Doc remote_copy = copy_by_update(92, remote, root);
  CHECK_EQ(contents(local_copy, root), contents(local, root));
  CHECK_EQ(contents(remote_copy, root), contents(remote, root));

  // One exchange round is what it takes for the observer write to reach the other document.
  std::vector<Doc*> docs{&remote, &local};
  exchange(docs, root);
  CHECK_EQ(contents(remote, root), contents(local, root));
  CHECK(connection.connected());
}

TEST_CASE("observer write-back converges whatever order the updates arrive in") {
  constexpr std::string_view root = "root";
  Doc first(21);
  Doc second(22);
  MapRef first_map = first.map(root);
  MapRef second_map = second.map(root);
  WriteBack back{second_map};
  const Connection connection = second_map.observe(write_back, &back);

  (void)first_map.set("k", Any{"first"});
  (void)second_map.set("k", Any{"second"});
  const std::vector<byte> first_update = full_update(first);
  const std::vector<byte> second_update = full_update(second);

  Doc forward(31);
  Doc backward(32);
  (void)forward.map(root);
  (void)backward.map(root);
  REQUIRE(forward.apply_update(first_update).has_value());
  REQUIRE(forward.apply_update(second_update).has_value());
  REQUIRE(backward.apply_update(second_update).has_value());
  REQUIRE(backward.apply_update(first_update).has_value());

  CHECK_EQ(contents(forward, root), contents(backward, root));
  CHECK_EQ(contents(forward, root), R"({"k":"second","observed-k":"seen"})");
  CHECK(connection.connected());
}

TEST_CASE("a document always reproduces itself from its own state") {
  constexpr std::string_view root = "root";
  Doc source(41);
  Doc sink(42);
  MapRef source_map = source.map(root);
  MapRef sink_map = sink.map(root);
  WriteBack back{sink_map};
  const Connection connection = sink_map.observe(write_back, &back);

  for (int step = 0; step < 8; ++step) {
    (void)source_map.set("k" + std::to_string(step % 3), Any{step});
    if (step % 2 == 0) {
      REQUIRE(sink.apply_update(source.encode_state_as_update()).has_value());
    }
    if (step % 3 == 0 && sink_map.contains("k0")) {
      CHECK(sink_map.erase("k0"));
    }
    Doc copy = copy_by_update(static_cast<std::uint64_t>(100 + step), sink, root);
    CHECK_EQ(contents(copy, root), contents(sink, root));
  }
  CHECK(connection.connected());
}
