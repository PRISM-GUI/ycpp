// yjs/src/types/AbstractType.js (parent._map) and the YATA sets of yjs/src/structs/Item.js integrate
#include "ycpp/index.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "growth.hpp"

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

KeyIndex::KeyIndex(KeyPool* keys, std::pmr::memory_resource* memory)
    : pool_(keys), entries_(memory), table_(memory) {}

const ID* KeyIndex::find(std::string_view key) const {
  const Entry* match = entry(key);
  return match != nullptr ? &match->id : nullptr;
}

// One hash and one probe: the entries name their key by pool slot, so the index does not ask the
// pool for the slot first (that would hash the key twice per lookup).
const KeyIndex::Entry* KeyIndex::entry(std::string_view key) const {
  const std::uint64_t hash = hash_text(key);
  const std::size_t index = table_.probe(hash, [&](std::size_t candidate) {
    const Entry& entry = entries_[candidate];
    return entry.tag == hash_tag(hash) && pool_->text(entry.key_slot) == key;
  });
  return index == IndexTable::npos ? nullptr : &entries_[index];
}

void KeyIndex::assign(std::string_view key, ID id) {
  const std::uint64_t hash = hash_text(key);
  const std::uint32_t slot = pool_->intern_slot(hash, key);
  const std::size_t index = table_.probe(hash, [&](std::size_t candidate) {
    return entries_[candidate].key_slot == slot;
  });
  if (index != IndexTable::npos) {
    entries_[index].id = id;
    return;
  }
  reserve_one(entries_);
  entries_.push_back(Entry{slot, hash_tag(hash), id});
  table_.reserve(entries_.size(), [this](std::size_t entry) {
    return pool_->hash(entries_[entry].key_slot);
  });
  table_.insert(hash, entries_.size() - 1);
}

void KeyIndex::clear() {
  entries_.clear();
  table_.clear();
}

KeyPool::KeyPool(std::pmr::memory_resource* memory)
    : arena_(new std::pmr::monotonic_buffer_resource(memory)), keys_(memory), table_(memory) {}

std::string_view KeyPool::intern(std::string_view key) { return text(intern_slot(key)); }

std::uint32_t KeyPool::intern_slot(std::string_view key) {
  return intern_slot(hash_text(key), key);
}

std::uint32_t KeyPool::intern_slot(std::uint64_t hash, std::string_view key) {
  const std::size_t existing = find_index(hash, key);
  if (existing != IndexTable::npos) {
    return static_cast<std::uint32_t>(existing);
  }
  if (key.size() > UINT32_MAX) {
    std::abort();
  }
  char* text = static_cast<char*>(arena_->allocate(key.empty() ? 1 : key.size(), 1));
  if (!key.empty()) {
    std::memcpy(text, key.data(), key.size());
  }
  reserve_one(keys_);
  keys_.push_back(Key{text, hash, static_cast<std::uint32_t>(key.size())});
  table_.reserve(keys_.size(), [this](std::size_t index) {
    return keys_[index].hash;
  });
  table_.insert(hash, keys_.size() - 1);
  return static_cast<std::uint32_t>(keys_.size() - 1);
}

std::optional<std::uint32_t> KeyPool::find(std::string_view key) const {
  return find_slot(hash_text(key), key);
}

std::optional<std::uint32_t> KeyPool::find_slot(std::uint64_t hash, std::string_view key) const {
  const std::size_t index = find_index(hash, key);
  return index == IndexTable::npos ? std::nullopt
                                   : std::optional<std::uint32_t>(static_cast<std::uint32_t>(index));
}

IdSet::IdSet(std::pmr::memory_resource* memory) : ids_(memory), table_(memory) {}

bool IdSet::contains(ID id) const {
  const std::uint64_t hash = hash_id(id);
  return table_.probe(hash, [&](std::size_t candidate) { return ids_[candidate] == id; }) !=
         IndexTable::npos;
}

void IdSet::add(ID id) {
  const std::uint64_t hash = hash_id(id);
  if (contains(id)) {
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
