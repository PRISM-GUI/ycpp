// yjs/src/utils/StructStore.js
#include "ycpp/store.hpp"

#include <algorithm>
#include <cstdlib>
#include <new>
#include <utility>

namespace ycpp {

namespace {


}

const Struct& StructList::iterator::operator*() const { return store_->struct_at_slot(*at_); }

const Struct& StructList::operator[](std::size_t index) const {
  return store_->struct_at_slot(slots[index]);
}

std::span<const Slot> StructStore::slots_of(std::uint64_t client) const {
  const ClientStructs* entry = find(client);
  return entry == nullptr ? std::span<const Slot>{} : std::span<const Slot>{entry->structs.slots};
}

Slot StructStore::slot_of(ID id) const {
  const std::optional<Slot> found = locate(id);
  return found.value_or(no_slot);
}

Item* StructStore::item_at_slot(Slot slot) {
  return slot < slot_count_ ? std::get_if<Item>(&at(slot)) : nullptr;
}

const Item* StructStore::item_at_slot(Slot slot) const {
  return slot < slot_count_ ? std::get_if<Item>(&at(slot)) : nullptr;
}

std::uint32_t struct_length(const Struct& value) {
  if (const auto* item = std::get_if<Item>(&value)) {
    return content_length(item->content);
  }
  if (const auto* gc = std::get_if<Gc>(&value)) {
    return gc->len;
  }
  if (const auto* skip = std::get_if<Skip>(&value)) {
    return skip->len;
  }
  return 0;
}

std::uint32_t struct_clock(const Struct& value) {
  return struct_id(value).clock;
}

std::uint64_t struct_client(const Struct& value) { return struct_id(value).client; }

ID struct_id(const Struct& value) {
  if (const auto* item = std::get_if<Item>(&value)) {
    return item->id;
  }
  if (const auto* gc = std::get_if<Gc>(&value)) {
    return gc->id;
  }
  if (const auto* skip = std::get_if<Skip>(&value)) {
    return skip->id;
  }
  return ID{};
}

bool is_deleted_struct(const Struct& value) {
  if (std::holds_alternative<Gc>(value)) {
    return true;
  }
  const auto* item = std::get_if<Item>(&value);
  return item != nullptr && item->deleted;
}

std::size_t struct_index_at(const StructStore::ClientStructs& block, std::uint32_t clock) {
  std::size_t low = 0;
  std::size_t high = block.structs.size();
  while (low < high) {
    const std::size_t middle = (low + high) / 2;
    if (struct_clock(block.structs[middle]) <= clock) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }
  return low == 0 ? 0 : low - 1;
}

StructStore::StructStore(std::pmr::memory_resource* memory)
    : clients(memory), chunks(memory), free_slots(memory), client_table_(memory), memory_(memory) {}

StructStore::~StructStore() { free_chunks(); }

void StructStore::free_chunks() {
  for (Struct* chunk : chunks) {
    for (std::size_t offset = 0; offset < chunk_size; ++offset) {
      chunk[offset].~Struct();
    }
    memory_->deallocate(chunk, chunk_size * sizeof(Struct), alignof(Struct));
  }
  chunks.clear();
}

StructStore::StructStore(StructStore&& other) noexcept
    : clients(std::move(other.clients)),
      chunks(std::move(other.chunks)),
      free_slots(std::move(other.free_slots)),
      client_table_(std::move(other.client_table_)),
      memory_(other.memory_),
      slot_count_(other.slot_count_),
      hint_client_(other.hint_client_),
      hint_slot_(other.hint_slot_) {
  other.chunks.clear();
  other.slot_count_ = 0;
  rebind();
}

StructStore& StructStore::operator=(StructStore&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  free_chunks();
  clients = std::move(other.clients);
  chunks = std::move(other.chunks);
  free_slots = std::move(other.free_slots);
  client_table_ = std::move(other.client_table_);
  memory_ = other.memory_;
  slot_count_ = other.slot_count_;
  hint_client_ = other.hint_client_;
  hint_slot_ = other.hint_slot_;
  other.chunks.clear();
  other.slot_count_ = 0;
  rebind();
  return *this;
}

void StructStore::rebind() {
  for (ClientStructs& block : clients) {
    block.structs.store_ = this;
  }
}

namespace {

std::uint64_t client_hash(std::uint64_t client) { return hash_id(ID{client, 0}); }

}

const StructStore::ClientStructs* StructStore::find(std::uint64_t client) const {
  // A document usually writes to one client at a time, and that block is the last one added; the probe
  // below costs a hash for a single compare this way.
  if (!clients.empty() && clients.back().client == client) {
    return &clients.back();
  }
  const std::optional<std::size_t> index =
      client_table_.find(client_hash(client), [&](std::size_t candidate) {
        return clients[candidate].client == client;
      });
  return index.has_value() ? &clients[*index] : nullptr;
}

StructStore::ClientStructs* StructStore::find(std::uint64_t client) {
  return const_cast<ClientStructs*>(std::as_const(*this).find(client));
}

std::uint32_t StructStore::state_of(std::uint64_t client) const {
  const ClientStructs* entry = find(client);
  if (entry == nullptr || entry->structs.empty()) {
    return 0;
  }
  return struct_clock(entry->structs.back()) + struct_length(entry->structs.back());
}

std::optional<Slot> StructStore::locate(ID id) const {
  const ClientStructs* entry = nullptr;
  // Most lookups come from a walk that just resolved the struct before this one, or repeat the map
  // value it read a moment ago. With the cursor, the block lookup and the binary search both go away.
  if (hint_client_ < clients.size() && clients[hint_client_].client == id.client) {
    entry = &clients[hint_client_];
    const auto fits = [entry, clock = id.clock](std::size_t index) {
      if (index >= entry->structs.size()) {
        return false;
      }
      const Struct& value = entry->structs[index];
      const std::uint32_t start = struct_clock(value);
      return start <= clock && clock < start + struct_length(value);
    };
    for (const std::size_t candidate : {hint_slot_, hint_slot_ + 1}) {
      if (fits(candidate)) {
        hint_slot_ = candidate;
        return entry->structs.slots[candidate];
      }
    }
  }
  if (entry == nullptr) {
    entry = find(id.client);
    if (entry == nullptr || entry->structs.empty()) {
      return std::nullopt;
    }
  }
  // The first struct starting after id.clock, then the one before it.
  std::size_t low = 0;
  std::size_t high = entry->structs.size();
  while (low < high) {
    const std::size_t middle = low + (high - low) / 2;
    if (struct_clock(entry->structs[middle]) <= id.clock) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }
  if (low == 0) {
    return std::nullopt;
  }
  const std::size_t match = low - 1;
  if (id.clock >= struct_clock(entry->structs[match]) + struct_length(entry->structs[match])) {
    return std::nullopt;
  }
  hint_client_ = static_cast<std::size_t>(entry - clients.data());
  hint_slot_ = match;
  return entry->structs.slots[match];
}

Slot StructStore::allocate() {
  if (!free_slots.empty()) {
    const Slot slot = free_slots.back();
    free_slots.pop_back();
    return slot;
  }
  // no_slot is the "absent neighbour" sentinel, so the slot space stops one short of 2^32. A document
  // that large is out of memory long before, but wrapping here would turn links into nonsense.
  if (slot_count_ >= no_slot) {
    std::abort();
  }
  const Slot slot = static_cast<Slot>(slot_count_++);
  if (slot % chunk_size == 0) {
    auto* chunk =
        static_cast<Struct*>(memory_->allocate(chunk_size * sizeof(Struct), alignof(Struct)));
    for (std::size_t offset = 0; offset < chunk_size; ++offset) {
      new (&chunk[offset]) Struct{};
    }
    chunks.push_back(chunk);
  }
  return slot;
}

void StructStore::release(Slot slot) {
  at(slot) = Struct{};
  free_slots.push_back(slot);
}

Slot StructStore::insert(Struct value) {
  const std::uint64_t client = struct_client(value);
  if (find(client) == nullptr) {
    clients.push_back(ClientStructs{client, StructList(this, clients.get_allocator().resource())});
    client_table_.reserve(clients.size(), [this](std::size_t index) {
      return client_hash(clients[index].client);
    });
    client_table_.insert(client_hash(client), clients.size() - 1);
  }
  ClientStructs& block = *find(client);
  StructList& structs = block.structs;
  const std::uint32_t clock = struct_clock(value);
  // A decoded block arrives in clock order, so appending is the common case; a split or a late
  // struct searches.
  std::size_t where = structs.size();
  if (where > 0 && struct_clock(structs[where - 1]) > clock) {
    where = struct_index_at(block, clock) + 1;
  }
  const Slot slot = allocate();
  at(slot) = std::move(value);
  structs.slots.insert(structs.slots.begin() + static_cast<std::ptrdiff_t>(where), slot);
  return slot;
}

void StructStore::reindex_clients() {
  client_table_.clear();
  client_table_.reserve(clients.size(), [this](std::size_t index) {
    return client_hash(clients[index].client);
  });
  for (std::size_t index = 0; index < clients.size(); ++index) {
    client_table_.insert(client_hash(clients[index].client), index);
  }
}

void StructStore::begin_block(std::uint64_t client) {
  clients.push_back(ClientStructs{client, StructList(this, clients.get_allocator().resource())});
}

Slot StructStore::append(Struct value) {
  const Slot slot = allocate();
  at(slot) = std::move(value);
  clients.back().structs.slots.push_back(slot);
  return slot;
}

Item* StructStore::item_at(ID id) {
  const auto slot = locate(id);
  if (!slot) {
    return nullptr;
  }
  Item* item = item_at_slot(*slot);
  return item != nullptr && item->id.clock == id.clock ? item : nullptr;
}

const Item* StructStore::item_at(ID id) const {
  const auto slot = locate(id);
  if (!slot) {
    return nullptr;
  }
  const Item* item = item_at_slot(*slot);
  return item != nullptr && item->id.clock == id.clock ? item : nullptr;
}

Item* StructStore::item_containing(ID id) {
  const auto slot = locate(id);
  return slot ? item_at_slot(*slot) : nullptr;
}

const Item* StructStore::item_containing(ID id) const {
  const auto slot = locate(id);
  return slot ? item_at_slot(*slot) : nullptr;
}

}
