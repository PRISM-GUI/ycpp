// y-protocols/awareness.js
#pragma once

#include <cstdint>
#include <expected>
#include <memory_resource>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/error.hpp"

namespace ycpp {

class Doc;

inline constexpr std::uint64_t awareness_outdated_timeout = 30000;

enum class AwarenessKind {
  // A state appeared, changed value, or went away.
  change,
  // Any state was written at all, changed value or not.
  update,
};

struct AwarenessChanges {
  explicit AwarenessChanges(std::pmr::memory_resource* memory = std::pmr::new_delete_resource())
      : added(memory), updated(memory), removed(memory) {}

  std::pmr::vector<std::uint64_t> added;
  std::pmr::vector<std::uint64_t> updated;
  std::pmr::vector<std::uint64_t> removed;
};

struct AwarenessMeta {
  std::uint64_t clock = 0;
  std::uint64_t last_updated = 0;
};

// y-protocols hands its origin to the observers untouched: the local client, a peer, or a string
// such as "timeout". It travels as an Any for the same reason the state does.
using AwarenessObserver = void (*)(void* context, AwarenessKind kind, const AwarenessChanges& changes,
                                   const Any& origin);

// The states a set of clients publishes, with the clock and timestamp y-protocols keeps per client.
// No timer of its own: the caller drives the clock by passing `now_ms` and calls check_outdated.
class Awareness {
public:
  explicit Awareness(std::uint64_t client_id, std::uint64_t now_ms,
                     std::uint64_t outdated_timeout = awareness_outdated_timeout,
                     std::pmr::memory_resource* memory = std::pmr::new_delete_resource());
  explicit Awareness(const Doc& doc, std::uint64_t now_ms,
                     std::uint64_t outdated_timeout = awareness_outdated_timeout,
                     std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  std::uint64_t client_id() const { return client_id_; }
  std::uint64_t outdated_timeout() const { return outdated_timeout_; }
  std::pmr::memory_resource* memory() const { return memory_; }

  // Clients with a state: one without one has left, and is not counted.
  std::size_t state_count() const;
  // Clients ever accepted from the wire, with or without a state: y-protocols' meta size. A message
  // that names a client without a newer clock records nothing for it.
  std::size_t client_count() const;
  // The local state, or nullptr once it is removed.
  const Any* local_state() const;
  const Any* state_of(std::uint64_t client_id) const;
  std::optional<AwarenessMeta> meta_of(std::uint64_t client_id) const;

  // A default-constructed (undefined) state removes the local state, which is a disconnect.
  void set_local_state(const Any& state, std::uint64_t now_ms);
  // A no-op while the local state is absent, as y-protocols' spread of a null state.
  void set_local_state_field(std::string_view field, const Any& value, std::uint64_t now_ms);

  // Renews the local state when half the timeout passed, and drops every other client that has been
  // silent for the whole timeout. Returns the removed clients; the caller sends them out.
  std::pmr::vector<std::uint64_t> check_outdated(std::uint64_t now_ms);

  // Refuses a client this awareness never heard from, as y-protocols throws for one.
  std::expected<std::pmr::vector<byte>, Error> encode_update(
      std::span<const std::uint64_t> clients) const;
  // Drops every client the message removes unless its clock is newer, and never lets a peer remove
  // the local state: that one bumps the local clock instead.
  std::expected<void, Error> apply_update(std::span<const byte> update, const Any& origin,
                                          std::uint64_t now_ms);
  // Removes `clients` whatever their clock, as a peer that closed its connection does.
  void remove_states(std::span<const std::uint64_t> clients, const Any& origin,
                     std::uint64_t now_ms);

  std::uint64_t observe(AwarenessObserver observer, void* context);
  void unobserve(std::uint64_t id);

private:
  struct Entry {
    std::uint64_t client = 0;
    Any state;
    AwarenessMeta meta;
    // y-protocols keeps a meta for every client it ever heard from: a state that comes back is an
    // update, not an addition. A default Entry is pushed before its first wire entry is applied.
    bool known = false;
  };
  struct Observer {
    std::uint64_t id = 0;
    AwarenessObserver function = nullptr;
    void* context = nullptr;
  };
  // One mutation's classification, before it is handed to the observers as the two events.
  struct Observation {
    explicit Observation(std::pmr::memory_resource* memory)
        : added(memory), updated(memory), filtered(memory), removed(memory) {}

    std::pmr::vector<std::uint64_t> added;
    std::pmr::vector<std::uint64_t> updated;
    std::pmr::vector<std::uint64_t> filtered;
    std::pmr::vector<std::uint64_t> removed;
  };

  Entry* find(std::uint64_t client_id);
  const Entry* find(std::uint64_t client_id) const;
  void publish(const Observation& observation, const Any& origin);
  void emit(AwarenessKind kind, const AwarenessChanges& changes, const Any& origin) const;

  std::uint64_t client_id_ = 0;
  std::uint64_t outdated_timeout_ = awareness_outdated_timeout;
  std::pmr::memory_resource* memory_ = std::pmr::new_delete_resource();
  // Sorted by client: a lookup is a binary search, and an update is appended then sorted once.
  std::pmr::vector<Entry> entries_;
  std::pmr::vector<Observer> observers_;
  std::uint64_t next_observer_ = 1;
};

using AwarenessStateTransform = std::expected<Any, Error> (*)(void* context, const Any& state);

// Re-encodes every state of the message through `transform`, keeping the framing: a caller rewrites a
// peer's published states before forwarding them.
std::expected<std::pmr::vector<byte>, Error> modify_awareness_update(
    std::span<const byte> update, AwarenessStateTransform transform, void* context,
    std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

// True when the message body is exactly one length-prefixed awareness update carrying a single entry
// that removes its state. That is the shape y-websocket hands a server after the message type; the
// outer frame (type byte included) and the bare update are not accepted.
bool is_awareness_disconnect_message(std::span<const byte> message);

}
