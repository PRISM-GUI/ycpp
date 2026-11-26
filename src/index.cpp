// yjs/src/types/AbstractType.js (parent._map) and the YATA sets of yjs/src/structs/Item.js integrate
#include "ycpp/index.hpp"

#include <algorithm>
#include <cstring>

namespace ycpp {

std::uint64_t hash_text(std::string_view text) {
  std::uint64_t value = 0xcbf29ce484222325ull;
  for (const char letter : text) {
    value ^= static_cast<unsigned char>(letter);
    value *= 0x100000001b3ull;
  }
  value ^= value >> 33;
  value *= 0xff51afd7ed558ccdull;
  value ^= value >> 33;
  return value;
}

std::uint64_t hash_id(ID id) {
  std::uint64_t value = id.clock * 0x9e3779b97f4a7c15ull + id.client;
  value ^= value >> 33;
  value *= 0xff51afd7ed558ccdull;
  value ^= value >> 33;
  return value;
}

IndexTable::IndexTable(std::pmr::memory_resource* memory) : slots_(memory) {}

void IndexTable::insert(std::uint64_t hash, std::size_t index) {
  const std::size_t mask = slots_.size() - 1;
  std::size_t slot = static_cast<std::size_t>(hash) & mask;
  while (slots_[slot] != 0) {
    slot = (slot + 1) & mask;
  }
  slots_[slot] = static_cast<std::uint32_t>(index + 1);
}

void IndexTable::clear() { std::fill(slots_.begin(), slots_.end(), 0); }

KeyIndex::KeyIndex(std::pmr::memory_resource* memory) : entries_(memory), table_(memory) {}

const ID* KeyIndex::find(std::string_view key) const {
  const std::uint64_t hash = hash_text(key);
  const std::optional<std::size_t> index =
      table_.find(hash, [&](std::size_t candidate) { return entries_[candidate].key == key; });
  return index.has_value() ? &entries_[*index].id : nullptr;
}

void KeyIndex::assign(std::string_view key, ID id) {
  const std::uint64_t hash = hash_text(key);
  const std::optional<std::size_t> index =
      table_.find(hash, [&](std::size_t candidate) { return entries_[candidate].key == key; });
  if (index.has_value()) {
    entries_[*index].id = id;
    return;
  }
  entries_.push_back(Entry{key, id});
  table_.reserve(entries_.size(), [this](std::size_t entry) { return hash_text(entries_[entry].key); });
  table_.insert(hash, entries_.size() - 1);
}

void KeyIndex::clear() {
  entries_.clear();
  table_.clear();
}

KeyPool::KeyPool(std::pmr::memory_resource* memory)
    : memory_(memory),
      arena_(new std::pmr::monotonic_buffer_resource(memory)),
      keys_(memory),
      table_(memory) {}

std::string_view KeyPool::intern(std::string_view key) {
  const std::uint64_t hash = hash_text(key);
  const std::optional<std::size_t> existing =
      table_.find(hash, [&](std::size_t index) { return keys_[index] == key; });
  if (existing.has_value()) {
    return keys_[*existing];
  }
  auto* const copy = static_cast<char*>(arena_->allocate(key.empty() ? 1 : key.size(), 1));
  std::memcpy(copy, key.data(), key.size());
  const std::string_view stored(copy, key.size());
  keys_.push_back(stored);
  table_.reserve(keys_.size(), [this](std::size_t index) { return hash_text(keys_[index]); });
  table_.insert(hash, keys_.size() - 1);
  return stored;
}

IdSet::IdSet(std::pmr::memory_resource* memory) : ids_(memory), table_(memory) {}

bool IdSet::contains(ID id) const {
  const std::uint64_t hash = hash_id(id);
  return table_.find(hash, [&](std::size_t candidate) { return ids_[candidate] == id; }).has_value();
}

void IdSet::add(ID id) {
  const std::uint64_t hash = hash_id(id);
  if (table_.find(hash, [&](std::size_t candidate) { return ids_[candidate] == id; }).has_value()) {
    return;
  }
  ids_.push_back(id);
  table_.reserve(ids_.size(), [this](std::size_t entry) { return hash_id(ids_[entry]); });
  table_.insert(hash, ids_.size() - 1);
}

void IdSet::clear() {
  ids_.clear();
  table_.clear();
}

}
