// yjs/src/utils/encoding.js writeStateVector and readStateVector
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory_resource>
#include <span>
#include <utility>
#include <vector>

#include "ycpp/encoding.hpp"
#include "ycpp/error.hpp"

namespace ycpp {

// Client to next expected clock. Entries stay sorted by client so that encoding,
// which Yjs writes in descending client order, needs no extra allocation.
class StateVector {
public:
  explicit StateVector(std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  void set(std::uint64_t client, std::uint32_t clock);
  std::uint32_t get(std::uint64_t client) const;
  std::size_t size() const { return entries_.size(); }
  std::span<const std::pair<std::uint64_t, std::uint32_t>> entries() const { return entries_; }
  void clear() { entries_.clear(); }

  void encode(Encoder& encoder) const;
  static std::expected<StateVector, Error> decode(Decoder& decoder);

private:
  std::pmr::vector<std::pair<std::uint64_t, std::uint32_t>> entries_;
};

}
