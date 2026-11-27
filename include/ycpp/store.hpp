// yjs/src/utils/StructStore.js
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <span>
#include <vector>

#include "ycpp/id.hpp"
#include "ycpp/index.hpp"
#include "ycpp/item.hpp"

namespace ycpp {

struct StructStore;

// One client's structs in clock order, held as 4-byte arena slots. Reads go through the arena, so a
// split appends a slot and fixes two neighbours instead of moving every struct after it.
class StructList {
public:
  StructList() = default;
  StructList(const StructStore* store, std::pmr::memory_resource* memory)
      : slots(memory), store_(store) {}

  class iterator {
  public:
    iterator() = default;
    iterator(const StructStore* store, const Slot* at) : store_(store), at_(at) {}

    const Struct& operator*() const;
    const Struct* operator->() const { return &**this; }
    iterator& operator++() {
      ++at_;
      return *this;
    }
    iterator operator++(int) {
      iterator copy = *this;
      ++at_;
      return copy;
    }
    bool operator==(const iterator& other) const { return at_ == other.at_; }

  private:
    const StructStore* store_ = nullptr;
    const Slot* at_ = nullptr;
  };

  iterator begin() const { return iterator{store_, slots.data()}; }
  iterator end() const { return iterator{store_, slots.data() + slots.size()}; }

  const Struct& operator[](std::size_t index) const;
  const Struct& front() const { return (*this)[0]; }
  const Struct& back() const { return (*this)[slots.size() - 1]; }
  std::size_t size() const { return slots.size(); }
  bool empty() const { return slots.empty(); }

  std::pmr::vector<Slot> slots;

private:
  friend struct StructStore;
  const StructStore* store_ = nullptr;
};

// Structs per client, sorted by clock, each owned by one arena slot. A client's slots hold the whole
// history ycpp knows.
struct StructStore {
  struct ClientStructs {
    std::uint64_t client = 0;
    StructList structs;
  };

  explicit StructStore(std::pmr::memory_resource* memory = std::pmr::new_delete_resource());
  ~StructStore();
  StructStore(const StructStore&) = delete;
  StructStore& operator=(const StructStore&) = delete;
  StructStore(StructStore&& other) noexcept;
  StructStore& operator=(StructStore&& other) noexcept;

  const ClientStructs* find(std::uint64_t client) const;
  ClientStructs* find(std::uint64_t client);

  // Next clock ycpp expects from a client, which is the end of its last struct.
  std::uint32_t state_of(std::uint64_t client) const;

  // The slot holding the struct that covers id.clock, if any.
  std::optional<Slot> locate(ID id) const;

  // Inserts keeping the client's slots sorted by clock, and returns the new slot.
  Slot insert(Struct value);

  // Decoding appends block by block: begin_block starts a client's block, append fills it. The
  // caller feeds structs in clock order, which is what the wire guarantees.
  void begin_block(std::uint64_t client);
  // Rebuilds the client lookup after `clients` was reordered or rebuilt wholesale.
  void reindex_clients();
  Slot append(Struct value);

  // Frees a slot whose struct was merged into a neighbour.
  void release(Slot slot);
  // Every slot ever allocated (released ones included): a walk that follows links bounds its steps
  // by this, so a corrupted link cannot make it loop forever.
  std::size_t slot_count() const { return slot_count_; }

  const Struct& at(Slot slot) const { return chunk_of(slot)[slot % chunk_size]; }
  Struct& at(Slot slot) { return chunk_of(slot)[slot % chunk_size]; }

  // The item that starts exactly at id, or the one covering id.clock.
  Item* item_at(ID id);
  const Item* item_at(ID id) const;
  Item* item_containing(ID id);
  const Item* item_containing(ID id) const;
  Item* item_at_slot(Slot slot);
  const Item* item_at_slot(Slot slot) const;

  // Blocks in the order their first struct arrived, not by client: a hostile update can name clients
  // in descending order, and keeping them sorted would memmove the whole vector per block (O(n^2)).
  // Lookups probe `client_table_`; encoding sorts the blocks it writes by itself.
  std::pmr::vector<ClientStructs> clients;

  // Every live struct, plus the slots released by a merge, which wait here for reuse. Chunked so a
  // growing store never moves a struct: a chunk of pointers is 8 bytes per 64 structs to reallocate,
  // and an Item* stays valid across inserts.
  static constexpr std::size_t chunk_size = 64;
  std::pmr::vector<Struct*> chunks;
  std::pmr::vector<Slot> free_slots;
  // client id -> index in `clients`.
  IndexTable client_table_;

  std::span<const Slot> slots_of(std::uint64_t client) const;
  // no_slot when no struct covers the clock.
  Slot slot_of(ID id) const;
  Struct& struct_at_slot(Slot slot) { return at(slot); }
  const Struct& struct_at_slot(Slot slot) const { return at(slot); }

private:
  Struct* chunk_of(Slot slot) { return chunks[slot / chunk_size]; }
  const Struct* chunk_of(Slot slot) const { return chunks[slot / chunk_size]; }
  void rebind();
  void free_chunks();
  Slot allocate();

  std::pmr::memory_resource* memory_;
  std::size_t slot_count_ = 0;
  // The last struct locate() landed on, revalidated before use.
  mutable std::size_t hint_client_ = 0;
  mutable std::size_t hint_slot_ = 0;
};

std::uint32_t struct_length(const Struct& value);
std::uint32_t struct_clock(const Struct& value);
std::uint64_t struct_client(const Struct& value);
ID struct_id(const Struct& value);
bool is_deleted_struct(const Struct& value);

// Yjs findIndexSS: the index of the struct holding `clock`, which is the last one starting at or
// before it. A clock past every struct yields the last index.
std::size_t struct_index_at(const StructStore::ClientStructs& block, std::uint32_t clock);

}
