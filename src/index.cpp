// yjs/src/types/AbstractType.js (parent._map) and the YATA sets of yjs/src/structs/Item.js integrate
#include "ycpp/index.hpp"

#include <algorithm>
#include <cstring>

namespace ycpp {

// FNV-1a a word at a time, then a final mix: keys in a document share long prefixes
// ("peer12_key0007"), and a probe table needs their low bits spread. Hashing is on the path of
// every key write and every probe, so it reads eight bytes per multiply.
std::uint64_t hash_text(std::string_view text) {
  std::uint64_t value = 0xcbf29ce484222325ull ^ text.size();
  const char* data = text.data();
  const std::size_t size = text.size();
  std::size_t index = 0;
  for (; index + sizeof(std::uint64_t) <= size; index += sizeof(std::uint64_t)) {
    std::uint64_t word = 0;
    std::memcpy(&word, data + index, sizeof(word));
    value = (value ^ word) * 0x100000001b3ull;
  }
  if (index < size) {
    std::uint64_t tail = 0;
    for (std::size_t shift = 0; index < size; ++index, shift += 8) {
      tail |= static_cast<std::uint64_t>(static_cast<unsigned char>(data[index])) << shift;
    }
    value = (value ^ tail) * 0x100000001b3ull;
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
  const Entry* match = entry(key);
  return match != nullptr ? &match->id : nullptr;
}

// The whole entry, so a writer can reuse the interned key it already found.
const KeyIndex::Entry* KeyIndex::entry(std::string_view key) const {
  const std::uint64_t hash = hash_text(key);
  const std::optional<std::size_t> index = table_.find(hash, [&](std::size_t candidate) {
    const Entry& entry = entries_[candidate];
    return entry.hash == hash && entry.key == key;
  });
  return index.has_value() ? &entries_[*index] : nullptr;
}

void KeyIndex::assign(std::string_view key, ID id) {
  const std::uint64_t hash = hash_text(key);
  const std::optional<std::size_t> index = table_.find(hash, [&](std::size_t candidate) {
    const Entry& entry = entries_[candidate];
    return entry.hash == hash && entry.key == key;
  });
  if (index.has_value()) {
    entries_[*index].id = id;
    return;
  }
  entries_.push_back(Entry{key, id, hash});
  table_.reserve(entries_.size(),
                 [this](std::size_t entry) { return entries_[entry].hash; });
  table_.insert(hash, entries_.size() - 1);
}

void KeyIndex::clear() {
  entries_.clear();
  table_.clear();
}

KeyPool::KeyPool(std::pmr::memory_resource* memory)
    : arena_(new std::pmr::monotonic_buffer_resource(memory)),
      keys_(memory),
      table_(memory) {}

std::string_view KeyPool::intern(std::string_view key) {
  const std::uint64_t hash = hash_text(key);
  const std::optional<std::size_t> existing = table_.find(hash, [&](std::size_t index) {
    const Key& stored = keys_[index];
    return stored.hash == hash && stored.text == key;
  });
  if (existing.has_value()) {
    return keys_[*existing].text;
  }
  auto* const copy = static_cast<char*>(arena_->allocate(key.empty() ? 1 : key.size(), 1));
  if (!key.empty()) {
    std::memcpy(copy, key.data(), key.size());   // an empty view may hold a null data(): UB in memcpy
  }
  keys_.push_back(Key{std::string_view(copy, key.size()), hash});
  table_.reserve(keys_.size(), [this](std::size_t index) { return keys_[index].hash; });
  table_.insert(hash, keys_.size() - 1);
  return keys_.back().text;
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
