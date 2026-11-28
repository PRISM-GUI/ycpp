// yjs/src/utils/encoding.js applyUpdate: whatever a peer sends must leave the receiver usable.
// The read side of text is probed too: a hostile update can build any sequence the text core has to
// survive, and a local edit after it must land on a valid position.
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/awareness.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/map.hpp"
#include "ycpp/relative_position.hpp"
#include "ycpp/snapshot.hpp"
#include "ycpp/sync.hpp"
#include "ycpp/text.hpp"

namespace {

using ycpp::byte;
using ycpp::TextRef;

std::string_view printable(std::span<const byte> data, std::string& scratch, std::size_t offset,
                           std::size_t length) {
  scratch.clear();
  for (std::size_t index = 0; index < length; ++index) {
    scratch.push_back(static_cast<char>('a' + data[(offset + index) % data.size()] % 26));
  }
  return scratch;
}

// Roots are not enumerable yet, so the same few names an application would use are probed; the
// local edits build a text of their own whatever the update contained.
constexpr std::string_view roots[] = {"root", "t", "text", "a", "b"};

void probe_text(ycpp::Doc& doc, std::span<const byte> data) {
  for (const std::string_view name : roots) {
    TextRef text = doc.text(name);
    (void)text.length();
    (void)text.to_string();
    (void)text.to_delta();
  }

  std::string scratch;
  TextRef text = doc.text("root");
  const std::size_t length = text.length();
  const std::size_t index = data.empty() ? 0 : data[0] % (length + 1);
  const std::size_t room = length - index;

  // Clamped positions on purpose: the point is that no sequence element is trusted.
  (void)text.insert(index, printable(data, scratch, 1, 1 + data.size() % 8));
  const std::size_t erased = room == 0 ? 0 : data.size() % (room + 1);
  text.erase(index, erased);
  (void)text.format(index, erased, ycpp::AnyMap{});
  (void)text.insert_embed(index, ycpp::Any{static_cast<std::int64_t>(data.size())});
  (void)text.cleanup_formatting();
  (void)text.to_string();
  (void)text.to_delta();
}

// The same bytes through the v2 decoder, on its own: most inputs are not valid v1, and the v2 path
// must see them all. What it accepts must survive a round trip through its own encoding.
void check_v2(std::span<const byte> update) {
  ycpp::Doc decoded(3, true);
  if (!decoded.apply_update_v2(update).has_value()) return;
  const std::vector<ycpp::byte> state = decoded.encode_state_as_update_v2();
  ycpp::Doc copy(4, true);
  if (state.empty() || !copy.apply_update_v2(state).has_value() ||
      copy.to_json("root") != decoded.to_json("root")) {
    __builtin_trap();
  }
}

// Relative-position decoding is a second reader of untrusted bytes: whatever it accepts must
// re-encode, resolve and re-read its own JSON without walking off the end of the store.
void check_sticky(std::span<const byte> data) {
  const std::optional<ycpp::RelativePosition> position = ycpp::decode_relative_position(data);
  if (!position.has_value()) return;
  const std::vector<ycpp::byte> encoded = ycpp::encode_relative_position(*position);
  const std::optional<ycpp::RelativePosition> again = ycpp::decode_relative_position(encoded);
  if (!again.has_value() || !(*again == *position)) {
    __builtin_trap();
  }
  const std::optional<ycpp::RelativePosition> from_json =
      ycpp::relative_position_from_json(ycpp::relative_position_to_json(*position));
  if (!from_json.has_value() || !(*from_json == *position)) {
    __builtin_trap();
  }
  ycpp::Doc doc(5, false);
  (void)doc.text("t").insert(0, "abc");
  (void)doc.absolute_position(*position);
}

// A snapshot is another reader of untrusted bytes. What it accepts must re-encode to the same bytes
// and compare equal to itself, and creating a document from it must not walk off the store.
void check_snapshot(std::span<const byte> data) {
  auto round_trips = [](const std::expected<ycpp::Snapshot, ycpp::Error>& decoded) {
    if (!decoded.has_value()) return;
    if (!ycpp::equal_snapshots(*decoded, *decoded)) __builtin_trap();
  };
  round_trips(ycpp::decode_snapshot(data));
  round_trips(ycpp::decode_snapshot_v2(data));

  const std::expected<ycpp::Snapshot, ycpp::Error> decoded = ycpp::decode_snapshot(data);
  if (decoded.has_value()) {
    const std::expected<ycpp::Snapshot, ycpp::Error> again =
        ycpp::decode_snapshot(ycpp::encode_snapshot(*decoded));
    if (!again.has_value() || !ycpp::equal_snapshots(*again, *decoded)) __builtin_trap();
    ycpp::Doc origin(6, false);
    ycpp::Doc target(7, false);
    (void)ycpp::create_doc_from_snapshot(origin, *decoded, target);
  }
}

// A sync frame and a bare sync payload are both attacker-controlled: each entry point has to refuse
// what it cannot read and leave the document it applied to usable.
void check_sync(std::span<const byte> data) {
  ycpp::Doc doc(8, true);
  (void)ycpp::handle_message(data, doc);
  const std::expected<std::pmr::vector<ycpp::byte>, ycpp::Error> reply =
      ycpp::handle_sync_message(data, doc);

  const std::vector<ycpp::byte> update = doc.encode_state_as_update();
  ycpp::Doc copy(9, true);
  if (!copy.apply_update(update).has_value() || copy.to_json("root") != doc.to_json("root")) {
    __builtin_trap();
  }

  // A reply is itself a sync payload: the peer that asked has to accept it as well.
  if (reply.has_value() && !reply->empty()) {
    ycpp::Doc peer(10, true);
    if (!ycpp::handle_sync_message(*reply, peer).has_value()) {
      __builtin_trap();
    }
  }
  (void)doc.state_vector();
  (void)doc.to_json("root");
}

std::expected<ycpp::Any, ycpp::Error> identity_state(void*, const ycpp::Any& state) {
  return state;
}

// An awareness update builds states from JSON read off the wire, and every reader of them (the
// expiry check, the disconnect test, the rewriting pass) has to survive what it produced.
void check_awareness(std::span<const byte> data) {
  ycpp::Awareness awareness(1, 0);
  const ycpp::Any origin{"peer"};
  if (awareness.apply_update(data, origin, 0).has_value()) {
    // Applying twice must not invent clients, and a second clock reading expires what it kept.
    (void)awareness.apply_update(data, origin, 1);
    (void)awareness.check_outdated(ycpp::awareness_outdated_timeout);
    (void)awareness.check_outdated(ycpp::awareness_outdated_timeout * 2);
  }
  (void)ycpp::is_awareness_disconnect_message(data);
  (void)ycpp::modify_awareness_update(data, &identity_state, nullptr);
  const std::expected<std::pmr::vector<ycpp::byte>, ycpp::Error> encoded =
      awareness.encode_update({});
  if (!encoded || (!encoded->empty() && encoded->front() != 0)) {
    __builtin_trap();
  }
}

}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* raw, std::size_t size) {
  const std::span<const byte> update(reinterpret_cast<const byte*>(raw), size);

  check_v2(update);
  check_sticky(update);
  check_snapshot(update);
  check_sync(update);
  check_awareness(update);

  ycpp::Doc doc(1, true);
  if (!doc.apply_update(update).has_value()) {
    return 0;
  }

  // Applying the same update twice must change nothing: the second call is what a peer that
  // redelivers a packet does, and a receiver that grew on it would diverge for ever.
  const std::vector<ycpp::byte> once = doc.encode_state_as_update();
  (void)doc.apply_update(update);
  if (doc.encode_state_as_update() != once) {
    __builtin_trap();
  }

  // The delivered state must survive a round trip through its own encoding. This is checked before
  // the local probes below: a delete set that arrived ahead of the structs it covers is pending, and
  // then the live document keeps the values written afterwards while its own encoding deletes them.
  // Yjs behaves the same way, so the post-probe state is not something to compare.
  ycpp::Doc copy(2, true);
  (void)copy.apply_update(doc.encode_state_as_update());
  if (copy.to_json("root") != doc.to_json("root")) {
    __builtin_trap();
  }

  // The whole read side has to survive the state a hostile update produced.
  (void)doc.state_vector();
  (void)doc.to_json("root");
  ycpp::MapRef map = doc.map("root");
  (void)map.get("a");
  (void)map.size();
  (void)map.set("probe", ycpp::Any{1});
  (void)map.to_json();

  probe_text(doc, update);

  return 0;
}
