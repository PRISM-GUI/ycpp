// yjs/src/utils/StructStore.js
#pragma once

#include <cstdint>
#include <memory_resource>
#include <optional>
#include <span>
#include <vector>

#include "ycpp/id.hpp"
#include "ycpp/item.hpp"
#include "ycpp/struct_array.hpp"

namespace ycpp {

// Structs per client, sorted by clock. A client's array holds the whole history ycpp knows.
struct StructStore {
  struct ClientStructs {
    std::uint64_t client = 0;
    StructArray structs;
  };

  // One client's structs as arena slots, in clock order.
  struct ClientSlots {
    std::uint64_t client = 0;
    std::pmr::vector<Slot> slots;
  };

  explicit StructStore(std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  const ClientStructs* find(std::uint64_t client) const;
  ClientStructs* find(std::uint64_t client);

  // Next clock ycpp expects from a client, which is the end of its last struct.
  std::uint32_t state_of(std::uint64_t client) const;

  std::optional<ItemRef> locate(ID id) const;

  // Inserts keeping both levels sorted. ItemRefs stay valid only until the next insert.
  ItemRef insert(Struct value);

  const Struct& at(ItemRef ref) const;
  Struct& at(ItemRef ref);

  // The item that starts exactly at id, or the one covering id.clock.
  Item* item_at(ID id);
  const Item* item_at(ID id) const;
  Item* item_containing(ID id);
  const Item* item_containing(ID id) const;

  std::pmr::vector<ClientStructs> clients;

  // Step 1 of the arena move: every struct also lives in one append-only array, and each client keeps
  // the slots of its own structs in clock order. Nothing reads these yet, so they can only be built by
  // rebuild_arena() and never drift from `clients`.
  std::pmr::vector<Struct> arena;
  std::pmr::vector<ClientSlots> slot_index;
  void rebuild_arena();
  std::span<const Slot> slots_of(std::uint64_t client) const;
  Slot slot_of(ID id) const;
  Struct& struct_at_slot(Slot slot);
  const Struct& struct_at_slot(Slot slot) const;
  Item* item_at_slot(Slot slot);

private:
  // The last struct locate() landed on, revalidated before use.
  mutable std::size_t hint_client_ = 0;
  mutable std::size_t hint_struct_ = 0;
};

std::uint32_t struct_length(const Struct& value);
std::uint32_t struct_clock(const Struct& value);
std::uint64_t struct_client(const Struct& value);

// Yjs findIndexSS: the index of the struct holding `clock`, which is the last one starting at or
// before it. A clock past every struct yields the last index.
std::size_t struct_index_at(const StructStore::ClientStructs& block, std::uint32_t clock);

}
