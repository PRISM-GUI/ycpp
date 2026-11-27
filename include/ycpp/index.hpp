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
// A cheap reject for a probe: candidates in one chain rarely share it, so a mismatch costs two
// instructions where a string compare costs a call.
std::uint64_t hash_text(std::string_view text);
std::uint64_t hash_id(ID id);
inline std::uint32_t hash_tag(std::uint64_t hash) { return static_cast<std::uint32_t>(hash ^ (hash >> 32)); }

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

  // The index whose entry matches, or npos. A sentinel rather than an optional: this is on every
  // key lookup, and the optional's return machinery cost more than the probe itself.
  template <class Matches>
  std::size_t probe(std::uint64_t hash, Matches matches) const {
    if (slots_.empty()) {
      return npos;
    }
    const std::size_t mask = slots_.size() - 1;
    std::size_t slot = static_cast<std::size_t>(hash) & mask;
    while (slots_[slot] != 0) {
      if (const std::size_t index = slots_[slot] - 1; matches(index)) {
        return index;
      }
      slot = (slot + 1) & mask;
    }
    return npos;
  }

  static constexpr std::size_t npos = static_cast<std::size_t>(-1);

  // Room was reserved for one more entry, and the hash is not in the table yet.
  void insert(std::uint64_t hash, std::size_t index);

  void clear();

private:
  std::pmr::vector<std::uint32_t> slots_;
};

// One copy of every key a document names: an item keeps a view of the key it holds and of its root
// type's name instead of a 40-byte string each, and its container's key index points at the same
// pool by slot. Keys never move, so the views stay valid while the pool lives.
class KeyPool {
public:
  explicit KeyPool(std::pmr::memory_resource* memory = std::pmr::new_delete_resource());
  KeyPool(KeyPool&&) noexcept = default;
  KeyPool& operator=(KeyPool&&) noexcept = default;
  KeyPool(const KeyPool&) = delete;
  KeyPool& operator=(const KeyPool&) = delete;

  std::string_view intern(std::string_view key);
  // The slot a key was interned to, so an index can name the key with four bytes.
  std::uint32_t intern_slot(std::string_view key);
  // The same slot for a caller that already hashed the key: key lookups on the write path hash once.
  std::uint32_t intern_slot(std::uint64_t hash, std::string_view key);
  std::optional<std::uint32_t> find(std::string_view key) const;
  std::optional<std::uint32_t> find_slot(std::uint64_t hash, std::string_view key) const;
  std::string_view text(std::uint32_t slot) const { return {keys_[slot].text, keys_[slot].length}; }
  // The hash already computed when the key was interned, so a rehash never recomputes every key.
  std::uint64_t hash(std::uint32_t slot) const { return keys_[slot].hash; }

  std::size_t size() const { return keys_.size(); }

private:
  // A view into the arena plus its hash: 24 bytes of bookkeeping per key instead of a 40-byte
  // string, and no key hashed twice. The text never moves, so the views items hold stay valid.
  struct Key {
    const char* text = nullptr;
    std::uint64_t hash = 0;
    std::uint32_t length = 0;
  };

  // The keys' characters live in one arena, so they never move when a key is added.
  std::size_t find_index(std::uint64_t hash, std::string_view key) const {
    return table_.probe(hash, [&](std::size_t candidate) {
      const Key& stored = keys_[candidate];
      return stored.hash == hash && text(static_cast<std::uint32_t>(candidate)) == key;
    });
  }

  std::unique_ptr<std::pmr::monotonic_buffer_resource> arena_;
  std::pmr::vector<Key> keys_;
  IndexTable table_;
};

// What one container's keys point at: `parent._map` in Yjs. The entries stay dense so walking them
// (JSON, observers, garbage collection) is a single pass, while a set is a probe instead of a scan.
// An entry names its key by pool slot, and reads it back through the pool.
class KeyIndex {
public:
  struct Entry {
    std::uint32_t key_slot = 0;
    std::uint32_t tag = 0;
    ID id;
  };

  explicit KeyIndex(KeyPool* keys,
                    std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  const ID* find(std::string_view key) const;
  const Entry* entry(std::string_view key) const;
  void assign(std::string_view key, ID id);
  std::string_view key(const Entry& entry) const { return pool_->text(entry.key_slot); }
  // A document's move constructor moves its containers to a new address, so they point at the new pool.
  void rebind(KeyPool* keys) { pool_ = keys; }
  void clear();

  std::size_t size() const { return entries_.size(); }
  bool empty() const { return entries_.empty(); }
  std::span<const Entry> entries() const { return entries_; }

private:
  KeyPool* pool_;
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
