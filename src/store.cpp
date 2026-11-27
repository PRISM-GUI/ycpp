// yjs/src/utils/StructStore.js
#include "ycpp/store.hpp"

#include <algorithm>
#include <utility>

namespace ycpp {

namespace {

bool same_client(const StructStore::ClientStructs& entry, std::uint64_t client) {
  return entry.client < client;
}

}

// The arena is the store's future home: items linked by slot instead of by id, so a neighbour hop is
// one indexed load. Step 1 only builds it alongside the id-keyed arrays; readers follow in step 2.
void StructStore::rebuild_arena() {
  arena.clear();
  slot_index.clear();
  for (ClientStructs& block : clients) {
    if (block.structs.empty()) {
      continue;
    }
    slot_index.push_back(ClientSlots{block.client, std::pmr::vector<Slot>(clients.get_allocator().resource())});
    std::pmr::vector<Slot>& slots = slot_index.back().slots;
    slots.reserve(block.structs.size());
    for (const Struct& value : block.structs) {
      slots.push_back(static_cast<Slot>(arena.size()));
      arena.push_back(value);
    }
  }
}

std::span<const Slot> StructStore::slots_of(std::uint64_t client) const {
  const auto position = std::lower_bound(slot_index.begin(), slot_index.end(), client,
                                        [](const ClientSlots& entry, std::uint64_t wanted) {
                                          return entry.client < wanted;
                                        });
  if (position == slot_index.end() || position->client != client) {
    return {};
  }
  return position->slots;
}

Slot StructStore::slot_of(ID id) const {
  const auto ref = locate(id);
  if (!ref) {
    return no_slot;
  }
  const std::span<const Slot> slots = slots_of(id.client);
  return ref->struct_index < slots.size() ? slots[ref->struct_index] : no_slot;
}

Struct& StructStore::struct_at_slot(Slot slot) { return arena[slot]; }

const Struct& StructStore::struct_at_slot(Slot slot) const { return arena[slot]; }

Item* StructStore::item_at_slot(Slot slot) {
  return slot < arena.size() ? std::get_if<Item>(&arena[slot]) : nullptr;
}

std::uint32_t struct_length(const Struct& value) {
  if (const auto* item = std::get_if<Item>(&value)) {
    return content_length(item->content);
  }
  if (const auto* gc = std::get_if<Gc>(&value)) {
    return gc->len;
  }
  return std::get<Skip>(value).len;
}

std::uint32_t struct_clock(const Struct& value) {
  if (const auto* item = std::get_if<Item>(&value)) {
    return item->id.clock;
  }
  if (const auto* gc = std::get_if<Gc>(&value)) {
    return gc->id.clock;
  }
  return std::get<Skip>(value).id.clock;
}

std::uint64_t struct_client(const Struct& value) {
  if (const auto* item = std::get_if<Item>(&value)) {
    return item->id.client;
  }
  if (const auto* gc = std::get_if<Gc>(&value)) {
    return gc->id.client;
  }
  return std::get<Skip>(value).id.client;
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
    : clients(memory), arena(memory), slot_index(memory) {}

const StructStore::ClientStructs* StructStore::find(std::uint64_t client) const {
  const auto match = std::lower_bound(clients.begin(), clients.end(), client, same_client);
  return match == clients.end() || match->client != client ? nullptr : &*match;
}

StructStore::ClientStructs* StructStore::find(std::uint64_t client) {
  const auto match = std::lower_bound(clients.begin(), clients.end(), client, same_client);
  return match == clients.end() || match->client != client ? nullptr : &*match;
}

std::uint32_t StructStore::state_of(std::uint64_t client) const {
  const ClientStructs* entry = find(client);
  if (entry == nullptr || entry->structs.empty()) {
    return 0;
  }
  return struct_clock(entry->structs.back()) + struct_length(entry->structs.back());
}

std::optional<ItemRef> StructStore::locate(ID id) const {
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
    for (const std::size_t candidate : {hint_struct_, hint_struct_ + 1}) {
      if (fits(candidate)) {
        hint_struct_ = candidate;
        return ItemRef{static_cast<std::uint32_t>(hint_client_),
                       static_cast<std::uint32_t>(candidate)};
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
  const auto client_index = static_cast<std::uint32_t>(entry - clients.data());
  hint_client_ = client_index;
  hint_struct_ = static_cast<std::uint32_t>(match);
  return ItemRef{client_index, static_cast<std::uint32_t>(match)};
}

ItemRef StructStore::insert(Struct value) {
  const std::uint64_t client = struct_client(value);
  const std::uint32_t clock = struct_clock(value);
  auto position = std::lower_bound(clients.begin(), clients.end(), client, same_client);
  if (position == clients.end() || position->client != client) {
    position = clients.insert(position,
                              ClientStructs{client, StructArray(clients.get_allocator().resource())});
  }
  StructArray& structs = position->structs;
  // A decoded block arrives in clock order, so appending is the common case; a split or a late
  // struct searches.
  std::size_t where = structs.size();
  if (where > 0 && struct_clock(structs[where - 1]) > clock) {
    std::size_t low = 0;
    while (low < where) {
      const std::size_t middle = low + (where - low) / 2;
      if (struct_clock(structs[middle]) <= clock) {
        low = middle + 1;
      } else {
        where = middle;
      }
    }
    where = low;
  }
  structs.insert(where, std::move(value));
  return ItemRef{static_cast<std::uint32_t>(position - clients.begin()),
                 static_cast<std::uint32_t>(where)};
}

const Struct& StructStore::at(ItemRef ref) const {
  return clients[ref.client_index].structs[ref.struct_index];
}

Struct& StructStore::at(ItemRef ref) {
  return clients[ref.client_index].structs[ref.struct_index];
}

Item* StructStore::item_at(ID id) {
  const auto ref = locate(id);
  if (!ref) {
    return nullptr;
  }
  Struct& value = at(*ref);
  Item* item = std::get_if<Item>(&value);
  return item != nullptr && item->id.clock == id.clock ? item : nullptr;
}

const Item* StructStore::item_at(ID id) const {
  const auto ref = locate(id);
  if (!ref) {
    return nullptr;
  }
  const Struct& value = at(*ref);
  const Item* item = std::get_if<Item>(&value);
  return item != nullptr && item->id.clock == id.clock ? item : nullptr;
}

Item* StructStore::item_containing(ID id) {
  const auto ref = locate(id);
  return ref == std::nullopt ? nullptr : std::get_if<Item>(&at(*ref));
}

const Item* StructStore::item_containing(ID id) const {
  const auto ref = locate(id);
  return ref == std::nullopt ? nullptr : std::get_if<Item>(&at(*ref));
}

}
