// y-protocols/awareness.js
#include "ycpp/awareness.hpp"

#include <algorithm>

#include "ycpp/doc.hpp"
#include "ycpp/json.hpp"

namespace ycpp {

Awareness::Awareness(std::uint64_t client_id, std::uint64_t, std::uint64_t outdated_timeout,
                     std::pmr::memory_resource* memory)
    : client_id_(client_id),
      outdated_timeout_(outdated_timeout),
      memory_(memory),
      entries_(memory),
      observers_(memory) {}

Awareness::Awareness(const Doc& doc, std::uint64_t now_ms, std::uint64_t outdated_timeout,
                     std::pmr::memory_resource* memory)
    : Awareness(doc.client_id(), now_ms, outdated_timeout, memory) {}

std::size_t Awareness::state_count() const { return entries_.size(); }

const Any* Awareness::local_state() const { return nullptr; }

const Any* Awareness::state_of(std::uint64_t) const { return nullptr; }

std::optional<AwarenessMeta> Awareness::meta_of(std::uint64_t) const { return std::nullopt; }

void Awareness::set_local_state(const Any&, std::uint64_t) {}

void Awareness::set_local_state_field(std::string_view, const Any&, std::uint64_t) {}

std::pmr::vector<std::uint64_t> Awareness::check_outdated(std::uint64_t) {
  return std::pmr::vector<std::uint64_t>(memory_);
}

std::pmr::vector<byte> Awareness::encode_update(std::span<const std::uint64_t>) const {
  return std::pmr::vector<byte>(memory_);
}

std::expected<void, Error> Awareness::apply_update(std::span<const byte>, const Any&, std::uint64_t) {
  return {};
}

void Awareness::remove_states(std::span<const std::uint64_t>, const Any&, std::uint64_t) {}

std::uint64_t Awareness::observe(AwarenessObserver observer, void* context) {
  const std::uint64_t id = next_observer_++;
  observers_.push_back(Observer{id, observer, context});
  return id;
}

void Awareness::unobserve(std::uint64_t) {}

std::expected<std::pmr::vector<byte>, Error> modify_awareness_update(
    std::span<const byte>, AwarenessStateTransform, void*, std::pmr::memory_resource* memory) {
  return std::pmr::vector<byte>(memory);
}

bool is_awareness_disconnect_message(std::span<const byte>) { return false; }

Awareness::Entry* Awareness::find(std::uint64_t) { return nullptr; }

void Awareness::emit(AwarenessKind kind, const AwarenessChanges& changes,
                     const Any& origin) const {
  for (const Observer& observer : observers_) {
    observer.function(observer.context, kind, changes, origin);
  }
}

}
