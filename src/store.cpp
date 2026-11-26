// yjs/src/utils/StructStore.js
#include "ycpp/store.hpp"

#include <algorithm>
#include <utility>

namespace ycpp {

namespace {

bool same_client(const StructStore::ClientStructs& entry, std::uint64_t client) {
  return entry.client < client;
}

bool same_clock(const Struct& entry, std::uint32_t clock) {
  return struct_clock(entry) < clock;
}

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

StructStore::StructStore(std::pmr::memory_resource* memory) : clients(memory) {}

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
  const ClientStructs* entry = find(id.client);
  if (entry == nullptr || entry->structs.empty()) {
    return std::nullopt;
  }
  const auto after =
      std::upper_bound(entry->structs.begin(), entry->structs.end(), id.clock,
                       [](std::uint32_t clock, const Struct& value) { return clock < struct_clock(value); });
  if (after == entry->structs.begin()) {
    return std::nullopt;
  }
  const auto match = after - 1;
  if (id.clock >= struct_clock(*match) + struct_length(*match)) {
    return std::nullopt;
  }
  return ItemRef{static_cast<std::uint32_t>(entry - clients.data()),
                 static_cast<std::uint32_t>(match - entry->structs.begin())};
}

ItemRef StructStore::insert(Struct value) {
  const std::uint64_t client = struct_client(value);
  const std::uint32_t clock = struct_clock(value);
  auto position = std::lower_bound(clients.begin(), clients.end(), client, same_client);
  if (position == clients.end() || position->client != client) {
    position = clients.insert(
        position, ClientStructs{client, std::pmr::vector<Struct>(clients.get_allocator().resource())});
  }
  std::pmr::vector<Struct>& structs = position->structs;
  const auto where = std::lower_bound(structs.begin(), structs.end(), clock, same_clock);
  const std::uint32_t struct_index = static_cast<std::uint32_t>(where - structs.begin());
  structs.insert(where, std::move(value));
  return ItemRef{static_cast<std::uint32_t>(position - clients.begin()), struct_index};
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

}
