// y-protocols/awareness.js
#include "ycpp/awareness.hpp"

#include <algorithm>

#include "ycpp/doc.hpp"
#include "ycpp/json.hpp"
#include "ycpp/sync.hpp"

namespace ycpp {

namespace {

// y-protocols adds one to a clock; the wire refuses anything past the safe integer range, so the last
// representable clock is where an add stops instead of wrapping to zero.
std::uint64_t bump_clock(std::uint64_t clock) {
  return clock >= max_wire_uint ? max_wire_uint : clock + 1;
}

bool elapsed(std::uint64_t now_ms, std::uint64_t then_ms, std::uint64_t span_ms) {
  return now_ms >= then_ms && now_ms - then_ms >= span_ms;
}

// A state that is undefined is how an entry says its client has left: the meta stays, so a late
// update cannot bring it back and a returning client is an update, not an addition.
bool has_state(const Any& state) { return state.kind() != AnyKind::undefined; }

AnyMap map_on(std::pmr::memory_resource* memory) {
  AnyMap map;
  map.entries = std::pmr::vector<std::pair<std::pmr::string, Any>>(memory);
  return map;
}

struct WireEntry {
  std::uint64_t client = 0;
  std::uint64_t clock = 0;
  Any state;
  bool removal = false;
};

// The whole message is read before anything is applied: a forged count or a truncated entry leaves
// the states untouched, and a count from the wire never sizes an allocation.
std::expected<std::pmr::vector<WireEntry>, Error> read_update(std::span<const byte> update,
                                                              std::pmr::memory_resource* memory) {
  Decoder decoder(update, memory);
  const std::expected<std::uint64_t, Error> count = decoder.read_var_uint();
  if (!count) {
    return std::unexpected(count.error());
  }
  std::pmr::vector<WireEntry> entries(memory);
  for (std::uint64_t index = 0; index < *count; ++index) {
    const std::expected<std::uint64_t, Error> client = decoder.read_var_uint();
    if (!client) {
      return std::unexpected(client.error());
    }
    const std::expected<std::uint64_t, Error> clock = decoder.read_var_uint();
    if (!clock) {
      return std::unexpected(clock.error());
    }
    const std::expected<std::string_view, Error> text = decoder.read_var_string_view();
    if (!text) {
      return std::unexpected(text.error());
    }
    const std::expected<Any, Error> state = parse_json(*text, memory);
    if (!state) {
      return std::unexpected(state.error());
    }
    WireEntry entry;
    entry.client = *client;
    entry.clock = *clock;
    entry.state = *state;
    entry.removal = state->kind() == AnyKind::null;
    entries.push_back(std::move(entry));
  }
  return entries;
}

}

Awareness::Awareness(std::uint64_t client_id, std::uint64_t now_ms, std::uint64_t outdated_timeout,
                     std::pmr::memory_resource* memory)
    : client_id_(client_id),
      outdated_timeout_(outdated_timeout),
      memory_(memory),
      entries_(memory),
      observers_(memory) {
  // y-protocols publishes an empty state at construction: the local client is present before it says
  // anything, and its first real state is an update.
  set_local_state(Any{map_on(memory_)}, now_ms);
}

Awareness::Awareness(const Doc& doc, std::uint64_t now_ms, std::uint64_t outdated_timeout,
                     std::pmr::memory_resource* memory)
    : Awareness(doc.client_id(), now_ms, outdated_timeout, memory) {}

std::size_t Awareness::client_count() const { return entries_.size(); }

std::size_t Awareness::state_count() const {
  return static_cast<std::size_t>(
      std::count_if(entries_.begin(), entries_.end(),
                    [](const Entry& entry) { return has_state(entry.state); }));
}

const Any* Awareness::local_state() const { return state_of(client_id_); }

const Any* Awareness::state_of(std::uint64_t client_id) const {
  const Entry* entry = find(client_id);
  return entry != nullptr && has_state(entry->state) ? &entry->state : nullptr;
}

std::optional<AwarenessMeta> Awareness::meta_of(std::uint64_t client_id) const {
  const Entry* entry = find(client_id);
  if (entry == nullptr) {
    return std::nullopt;
  }
  return entry->meta;
}

void Awareness::set_local_state(const Any& state, std::uint64_t now_ms) {
  // Copied first: a caller renewing the state may pass the one this entry already holds.
  const Any value = state;
  Entry* entry = find(client_id_);
  const std::uint64_t clock = entry == nullptr ? 0 : bump_clock(entry->meta.clock);
  const Any previous = entry == nullptr ? Any{} : entry->state;
  if (entry == nullptr) {
    const auto position = std::lower_bound(
        entries_.begin(), entries_.end(), client_id_,
        [](const Entry& candidate, std::uint64_t client) { return candidate.client < client; });
    entry = &*entries_.insert(position, Entry{});
    entry->client = client_id_;
  }
  entry->state = value;
  entry->meta = AwarenessMeta{clock, now_ms};
  entry->known = true;

  Observation observation(memory_);
  if (!has_state(value)) {
    observation.removed.push_back(client_id_);
  } else if (!has_state(previous)) {
    observation.added.push_back(client_id_);
  } else {
    observation.updated.push_back(client_id_);
    if (!(previous == value)) {
      observation.filtered.push_back(client_id_);
    }
  }
  publish(observation, Any{"local"});
}

void Awareness::set_local_state_field(std::string_view field, const Any& value,
                                      std::uint64_t now_ms) {
  const Entry* entry = find(client_id_);
  if (entry == nullptr || entry->state.kind() != AnyKind::map) {
    return;
  }
  AnyMap map = map_on(memory_);
  bool replaced = false;
  for (const auto& item : entry->state.as_map().entries) {
    if (item.first == field) {
      map.entries.emplace_back(item.first, value);
      replaced = true;
    } else {
      map.entries.push_back(item);
    }
  }
  if (!replaced) {
    map.entries.emplace_back(std::pmr::string(field, memory_), value);
  }
  set_local_state(Any{std::move(map)}, now_ms);
}

std::pmr::vector<std::uint64_t> Awareness::check_outdated(std::uint64_t now_ms) {
  const Entry* local = find(client_id_);
  if (local != nullptr && has_state(local->state) &&
      elapsed(now_ms, local->meta.last_updated, outdated_timeout_ / 2)) {
    const Any state = local->state;
    set_local_state(state, now_ms);
  }
  std::pmr::vector<std::uint64_t> removed(memory_);
  for (const Entry& entry : entries_) {
    if (entry.client != client_id_ && has_state(entry.state) &&
        elapsed(now_ms, entry.meta.last_updated, outdated_timeout_)) {
      removed.push_back(entry.client);
    }
  }
  if (!removed.empty()) {
    remove_states(removed, Any{"timeout"}, now_ms);
  }
  return removed;
}

std::expected<std::pmr::vector<byte>, Error> Awareness::encode_update(
    std::span<const std::uint64_t> clients) const {
  std::pmr::vector<const Entry*> known(memory_);
  for (const std::uint64_t client : clients) {
    const Entry* entry = find(client);
    if (entry == nullptr) {
      // y-protocols throws for a client it never heard from rather than sending a shorter update.
      return std::unexpected(Error::malformed);
    }
    known.push_back(entry);
  }
  Encoder encoder(memory_);
  encoder.write_var_uint(known.size());
  for (const Entry* entry : known) {
    encoder.write_var_uint(entry->client);
    encoder.write_var_uint(entry->meta.clock);
    encoder.write_var_string(to_json(entry->state));
  }
  std::pmr::vector<byte> bytes(memory_);
  bytes.assign(encoder.bytes().begin(), encoder.bytes().end());
  return bytes;
}

std::expected<void, Error> Awareness::apply_update(std::span<const byte> update, const Any& origin,
                                                   std::uint64_t now_ms) {
  const std::expected<std::pmr::vector<WireEntry>, Error> decoded = read_update(update, memory_);
  if (!decoded) {
    return std::unexpected(decoded.error());
  }

  // Every client named for the first time gets its entry before the wire order is replayed, so the
  // entries are sorted once instead of once per new client. `known` stays false until an entry of it
  // is accepted, which is how y-protocols tells an addition from an update.
  std::pmr::vector<std::uint64_t> fresh(memory_);
  for (const WireEntry& wire : *decoded) {
    if (find(wire.client) == nullptr) {
      fresh.push_back(wire.client);
    }
  }
  if (!fresh.empty()) {
    std::sort(fresh.begin(), fresh.end());
    fresh.erase(std::unique(fresh.begin(), fresh.end()), fresh.end());
    for (const std::uint64_t client : fresh) {
      Entry entry;
      entry.client = client;
      entries_.push_back(entry);
    }
    std::sort(entries_.begin(), entries_.end(),
              [](const Entry& left, const Entry& right) { return left.client < right.client; });
  }

  Observation observation(memory_);
  for (const WireEntry& wire : *decoded) {
    Entry* entry = find(wire.client);
    const bool present = has_state(entry->state);
    const bool accepted =
        entry->meta.clock < wire.clock ||
        (entry->meta.clock == wire.clock && wire.removal && present);
    if (!accepted) {
      continue;
    }
    const Any previous = entry->state;
    const bool known = entry->known;
    std::uint64_t clock = wire.clock;
    if (wire.removal) {
      if (wire.client == client_id_ && present) {
        // A peer cannot remove the local state: the bumped clock says this client is still here.
        clock = bump_clock(wire.clock);
      } else {
        entry->state = Any{};
      }
    } else {
      entry->state = wire.state;
    }
    entry->meta = AwarenessMeta{clock, now_ms};
    entry->known = true;

    if (!known && !wire.removal) {
      observation.added.push_back(wire.client);
    } else if (known && wire.removal) {
      observation.removed.push_back(wire.client);
    } else if (!wire.removal) {
      if (!(previous == entry->state)) {
        observation.filtered.push_back(wire.client);
      }
      observation.updated.push_back(wire.client);
    }
  }
  // A client whose first entry was refused (clock 0 and no state) is not a client y-protocols keeps:
  // its entry exists only so the replay could find it, and it goes away with the message.
  entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                [](const Entry& entry) { return !entry.known; }),
                 entries_.end());
  publish(observation, origin);
  return {};
}

void Awareness::remove_states(std::span<const std::uint64_t> clients, const Any& origin,
                              std::uint64_t now_ms) {
  Observation observation(memory_);
  for (const std::uint64_t client : clients) {
    Entry* entry = find(client);
    if (entry == nullptr || !has_state(entry->state)) {
      continue;
    }
    entry->state = Any{};
    if (client == client_id_) {
      entry->meta = AwarenessMeta{bump_clock(entry->meta.clock), now_ms};
    }
    observation.removed.push_back(client);
  }
  publish(observation, origin);
}

std::uint64_t Awareness::observe(AwarenessObserver observer, void* context) {
  const std::uint64_t id = next_observer_++;
  observers_.push_back(Observer{id, observer, context});
  return id;
}

void Awareness::unobserve(std::uint64_t id) {
  const auto found = std::find_if(
      observers_.begin(), observers_.end(),
      [id](const Observer& observer) { return observer.id == id; });
  if (found != observers_.end()) {
    observers_.erase(found);
  }
}

std::expected<std::pmr::vector<byte>, Error> modify_awareness_update(
    std::span<const byte> update, AwarenessStateTransform transform, void* context,
    std::pmr::memory_resource* memory) {
  Decoder decoder(update, memory);
  const std::expected<std::uint64_t, Error> count = decoder.read_var_uint();
  if (!count) {
    return std::unexpected(count.error());
  }
  Encoder encoder(memory);
  encoder.write_var_uint(*count);
  for (std::uint64_t index = 0; index < *count; ++index) {
    const std::expected<std::uint64_t, Error> client = decoder.read_var_uint();
    if (!client) {
      return std::unexpected(client.error());
    }
    const std::expected<std::uint64_t, Error> clock = decoder.read_var_uint();
    if (!clock) {
      return std::unexpected(clock.error());
    }
    const std::expected<std::string_view, Error> text = decoder.read_var_string_view();
    if (!text) {
      return std::unexpected(text.error());
    }
    const std::expected<Any, Error> state = parse_json(*text, memory);
    if (!state) {
      return std::unexpected(state.error());
    }
    const std::expected<Any, Error> modified = transform(context, *state);
    if (!modified) {
      return std::unexpected(modified.error());
    }
    encoder.write_var_uint(*client);
    encoder.write_var_uint(*clock);
    encoder.write_var_string(to_json(*modified));
  }
  std::pmr::vector<byte> bytes(memory);
  bytes.assign(encoder.bytes().begin(), encoder.bytes().end());
  return bytes;
}

bool is_awareness_disconnect_message(std::span<const byte> message) {
  Decoder decoder(message);
  const std::expected<std::uint64_t, Error> length = decoder.read_var_uint();
  if (!length || *length != decoder.rest().size()) {
    return false;
  }
  Decoder inner(decoder.rest());
  const std::expected<std::uint64_t, Error> count = inner.read_var_uint();
  if (!count || *count != 1) {
    return false;
  }
  if (!inner.read_var_uint() || !inner.read_var_uint()) {
    return false;
  }
  const std::expected<std::string_view, Error> text = inner.read_var_string_view();
  return text && *text == "null" && inner.rest().empty();
}

Awareness::Entry* Awareness::find(std::uint64_t client_id) {
  const auto found = std::lower_bound(
      entries_.begin(), entries_.end(), client_id,
      [](const Entry& entry, std::uint64_t client) { return entry.client < client; });
  return found != entries_.end() && found->client == client_id ? &*found : nullptr;
}

const Awareness::Entry* Awareness::find(std::uint64_t client_id) const {
  const auto found = std::lower_bound(
      entries_.begin(), entries_.end(), client_id,
      [](const Entry& entry, std::uint64_t client) { return entry.client < client; });
  return found != entries_.end() && found->client == client_id ? &*found : nullptr;
}

void Awareness::publish(const Observation& observation, const Any& origin) {
  const bool change = !observation.added.empty() || !observation.filtered.empty() ||
                      !observation.removed.empty();
  const bool update = !observation.added.empty() || !observation.updated.empty() ||
                      !observation.removed.empty();
  if (!change && !update) {
    return;
  }
  AwarenessChanges changes(memory_);
  changes.added.assign(observation.added.begin(), observation.added.end());
  changes.removed.assign(observation.removed.begin(), observation.removed.end());
  if (change) {
    changes.updated.assign(observation.filtered.begin(), observation.filtered.end());
    emit(AwarenessKind::change, changes, origin);
  }
  if (update) {
    changes.updated.assign(observation.updated.begin(), observation.updated.end());
    emit(AwarenessKind::update, changes, origin);
  }
}

void Awareness::emit(AwarenessKind kind, const AwarenessChanges& changes,
                     const Any& origin) const {
  for (const Observer& observer : observers_) {
    observer.function(observer.context, kind, changes, origin);
  }
}

}
