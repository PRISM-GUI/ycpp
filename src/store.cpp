// yjs/src/utils/StructStore.js
#include "ycpp/store.hpp"

#include <algorithm>

namespace ycpp {

StructStore::StructStore(std::pmr::memory_resource* memory) : clients(memory) {}

const StructStore::ClientStructs* StructStore::find(std::uint64_t client) const {
  const auto match = std::find_if(clients.begin(), clients.end(), [client](const ClientStructs& entry) {
    return entry.client == client;
  });
  return match == clients.end() ? nullptr : &*match;
}

std::uint32_t StructStore::state_of(std::uint64_t client) const {
  const ClientStructs* entry = find(client);
  if (entry == nullptr || entry->structs.empty()) {
    return 0;
  }
  const Struct& last = entry->structs.back();
  if (const auto* item = std::get_if<Item>(&last)) {
    return item->id.clock + content_length(item->content);
  }
  if (const auto* gc = std::get_if<Gc>(&last)) {
    return gc->id.clock + gc->len;
  }
  const auto& skip = std::get<Skip>(last);
  return skip.id.clock + skip.len;
}

std::optional<ItemRef> StructStore::locate(ID id) const {
  for (std::size_t client_index = 0; client_index < clients.size(); ++client_index) {
    const ClientStructs& entry = clients[client_index];
    if (entry.client != id.client) {
      continue;
    }
    for (std::size_t struct_index = 0; struct_index < entry.structs.size(); ++struct_index) {
      const Struct& current = entry.structs[struct_index];
      const ID current_id = std::holds_alternative<Item>(current)
                                ? std::get<Item>(current).id
                                : (std::holds_alternative<Gc>(current) ? std::get<Gc>(current).id
                                                                       : std::get<Skip>(current).id);
      if (current_id.clock == id.clock) {
        return ItemRef{static_cast<std::uint32_t>(client_index),
                       static_cast<std::uint32_t>(struct_index)};
      }
    }
  }
  return std::nullopt;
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

}
