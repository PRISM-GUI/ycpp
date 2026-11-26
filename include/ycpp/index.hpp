// yjs/src/types/AbstractType.js (parent._map) and the YATA sets of yjs/src/structs/Item.js integrate
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/id.hpp"

namespace ycpp {

// FNV-1a then a final mix: keys in a document share long prefixes ("peer12_key0007"), and a probe
// table needs their low bits spread.
std::uint64_t hash_text(std::string_view text);
std::uint64_t hash_id(ID id);

// Open-addressed probe table over entry indices: a slot holds index + 1, 0 means empty. The caller
// decides what an entry is and whether it matches, so the same table serves keys, ids and
// containers. Entries are never removed.
class IndexTable {
public:
  explicit IndexTable(std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  // Grows until `count` entries fit at a load of at most three quarters, rehashing what is already
  // there through `hash_of(index)`.
  template <class HashOf>
  void reserve(std::size_t count, HashOf hash_of) {
    const std::size_t capacity = slots_.empty() ? 8 : slots_.size();
    std::size_t target = capacity;
    while (count * 4 > target * 3) {
      target *= 2;
    }
    if (target == capacity && !slots_.empty()) {
      return;
    }
    std::pmr::vector<std::uint32_t> grown(target, 0, slots_.get_allocator().resource());
    const std::size_t mask = target - 1;
    for (const std::uint32_t slot : slots_) {
      if (slot == 0) {
        continue;
      }
      std::size_t place = static_cast<std::size_t>(hash_of(slot - 1)) & mask;
      while (grown[place] != 0) {
        place = (place + 1) & mask;
      }
      grown[place] = slot;
    }
    slots_ = std::move(grown);
  }

  template <class Matches>
  std::optional<std::size_t> find(std::uint64_t hash, Matches matches) const {
    if (slots_.empty()) {
      return std::nullopt;
    }
    const std::size_t mask = slots_.size() - 1;
    std::size_t slot = static_cast<std::size_t>(hash) & mask;
    while (slots_[slot] != 0) {
      if (const std::size_t index = slots_[slot] - 1; matches(index)) {
        return index;
      }
      slot = (slot + 1) & mask;
    }
    return std::nullopt;
  }

  // Room was reserved for one more entry, and the hash is not in the table yet.
  void insert(std::uint64_t hash, std::size_t index);

  void clear();

private:
  std::pmr::vector<std::uint32_t> slots_;
};

// One copy of every key a document names: an item keeps a view of the key it holds and of its root
// type's name instead of a 40-byte string each, and its container's key index points into the same
// pool. Keys never move, so the views stay valid while the pool lives.
class KeyPool {
public:
  explicit KeyPool(std::pmr::memory_resource* memory = std::pmr::new_delete_resource());
  KeyPool(KeyPool&&) noexcept = default;
  KeyPool& operator=(KeyPool&&) noexcept = default;

  std::string_view intern(std::string_view key);

private:
  // The hash travels with the key: a pool rehash and every later probe would otherwise pay for it
  // again, and a key is hashed several times per document (intern, assign, find).
  struct Key {
    std::string_view text;
    std::uint64_t hash = 0;
  };

  // Held by pointer so that moving the pool does not move the arena the keys live in.
  std::unique_ptr<std::pmr::monotonic_buffer_resource> arena_;
  std::pmr::vector<Key> keys_;
  IndexTable table_;
};

// What one container's keys point at: `parent._map` in Yjs. The entries stay dense so walking them
// (JSON, observers, garbage collection) is a single pass, while a set is a probe instead of a scan.
// A stored key is the caller's view, which must be one of the document's interned keys.
class KeyIndex {
public:
  struct Entry {
    std::string_view key;
    ID id;
    std::uint64_t hash = 0;
  };

  explicit KeyIndex(std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  const ID* find(std::string_view key) const;
  const Entry* entry(std::string_view key) const;
  void assign(std::string_view key, ID id);
  void clear();

  std::size_t size() const { return entries_.size(); }
  bool empty() const { return entries_.empty(); }
  std::span<const Entry> entries() const { return entries_; }

private:
  std::pmr::vector<Entry> entries_;
  IndexTable table_;
};

// The YATA scan's itemsBeforeOrigin and conflictingItems: a document can hold thousands of
// concurrent items at one position, so membership is a probe rather than a walk.
class IdSet {
public:
  explicit IdSet(std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  void add(ID id);
  bool contains(ID id) const;
  void clear();

  std::size_t size() const { return ids_.size(); }
  bool empty() const { return ids_.empty(); }

private:
  std::pmr::vector<ID> ids_;
  IndexTable table_;
};

}
