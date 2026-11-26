// yjs/src/utils/StructStore.js
#pragma once

#include <cstdint>
#include <memory_resource>
#include <optional>
#include <vector>

#include "ycpp/id.hpp"
#include "ycpp/item.hpp"

namespace ycpp {

// Structs per client, sorted by clock. A client's array holds the whole history ycpp knows.
struct StructStore {
  struct ClientStructs {
    std::uint64_t client = 0;
    std::pmr::vector<Struct> structs;
  };

  explicit StructStore(std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  const ClientStructs* find(std::uint64_t client) const;

  // Next clock ycpp expects from a client, which is the end of its last struct.
  std::uint32_t state_of(std::uint64_t client) const;

  std::optional<ItemRef> locate(ID id) const;

  std::pmr::vector<ClientStructs> clients;
};

std::uint32_t struct_length(const Struct& value);

}
