// yjs/src/structs/{AbstractStruct,Item,GC,Skip}.js
#pragma once

#include <cstdint>
#include <memory_resource>
#include <optional>
#include <string_view>
#include <variant>

#include "ycpp/content.hpp"
#include "ycpp/id.hpp"

namespace ycpp {

// Where an item lives: a root type key, or the ID of the item holding a nested type. Yjs leaves
// the parent out of the wire when the origin or right origin already tells it, which the
// monostate records. The key is a view into the document's KeyPool: item keys repeat, and a
// 40-byte string per item would be the largest field of an Item.
struct ParentKey {
  std::string_view key;
};

struct ParentItem {
  ID id;
};

using Parent = std::variant<std::monostate, ParentKey, ParentItem>;

struct Item {
  ID id;
  std::optional<ID> origin;
  std::optional<ID> right_origin;
  Parent parent;
  std::optional<std::string_view> parent_sub;
  Content content;
  // Neighbours are ids, not refs: a split inserts into the middle of a client's array and would
  // move every struct after it.
  std::optional<ID> left;
  std::optional<ID> right;
  bool deleted = false;
};

struct Gc {
  ID id;
  std::uint32_t len = 0;
};

struct Skip {
  ID id;
  std::uint32_t len = 0;
};

using Struct = std::variant<Item, Gc, Skip>;

// Every handle factory and child accessor goes through this one check: an item is a handle for a
// nested type only when it holds exactly that type. A key or index holding a YText would otherwise
// open as a YMap, and a local write would land in a container of the wrong kind.
inline const Item* nested_type(const Item* item, std::uint32_t type_ref) {
  if (item == nullptr || item->deleted) {
    return nullptr;
  }
  const ContentType* type = std::get_if<ContentType>(&item->content);
  return type != nullptr && type->type_ref == type_ref ? item : nullptr;
}

// Handle into a StructStore: which client's array, which index in it. Pointers cannot be used,
// the arrays move when a client gains structs.
struct ItemRef {
  std::uint32_t client_index = 0;
  std::uint32_t struct_index = 0;

  bool operator==(const ItemRef&) const = default;
};

}
