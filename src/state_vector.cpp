// yjs/src/utils/encoding.js writeStateVector and readStateVector
#include "ycpp/state_vector.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>

namespace ycpp {

namespace {

bool client_before(const std::pair<std::uint64_t, std::uint32_t>& entry, std::uint64_t client) {
  return entry.first < client;
}

// A later entry for the same client wins, as Map.set does in readStateVector.
void sort_and_dedupe(std::pmr::vector<std::pair<std::uint64_t, std::uint32_t>>& entries) {
  std::stable_sort(entries.begin(), entries.end(),
                   [](const std::pair<std::uint64_t, std::uint32_t>& lhs,
                      const std::pair<std::uint64_t, std::uint32_t>& rhs) {
                     return lhs.first < rhs.first;
                   });
  std::size_t write = 0;
  for (std::size_t read = 0; read < entries.size(); ++read) {
    const bool last_of_client =
        read + 1 == entries.size() || entries[read + 1].first != entries[read].first;
    if (last_of_client) {
      entries[write++] = entries[read];
    }
  }
  entries.resize(write);
}

}

StateVector::StateVector(std::pmr::memory_resource* memory) : entries_(memory) {}

void StateVector::set(std::uint64_t client, std::uint32_t clock) {
  const auto position = std::lower_bound(entries_.begin(), entries_.end(), client, client_before);
  if (position != entries_.end() && position->first == client) {
    position->second = clock;
    return;
  }
  entries_.insert(position, std::pair<std::uint64_t, std::uint32_t>{client, clock});
}

std::uint32_t StateVector::get(std::uint64_t client) const {
  const auto position = std::lower_bound(entries_.begin(), entries_.end(), client, client_before);
  return position != entries_.end() && position->first == client ? position->second : 0;
}

void StateVector::encode(Encoder& encoder) const {
  encoder.write_var_uint(entries_.size());
  for (std::size_t index = entries_.size(); index > 0; --index) {
    encoder.write_var_uint(entries_[index - 1].first);
    encoder.write_var_uint(entries_[index - 1].second);
  }
}

std::expected<StateVector, Error> StateVector::decode(Decoder& decoder) {
  const auto count = decoder.read_var_uint();
  if (!count) {
    return std::unexpected(count.error());
  }
  StateVector state(decoder.memory());
  for (std::uint64_t index = 0; index < *count; ++index) {
    const auto client = decoder.read_var_uint();
    if (!client) {
      return std::unexpected(client.error());
    }
    const auto clock = decoder.read_var_uint();
    if (!clock) {
      return std::unexpected(clock.error());
    }
    if (*clock > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(Error::malformed);
    }
    state.entries_.emplace_back(*client, static_cast<std::uint32_t>(*clock));
  }
  sort_and_dedupe(state.entries_);
  return state;
}

}
