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
  // Neighbours are slots, not pointers: the arena moves when it grows. A slot is 4 bytes where an
  // id is 16, and a split costs one appended slot instead of shifting a client's structs.
  Slot left = no_slot;
  Slot right = no_slot;
  bool deleted = false;
  // Yjs Item.redone: the id of the item the undo manager wrote in its place after it was undone.
  // Redo, relative positions and the undo walks follow this link instead of the deleted struct.
  std::optional<ID> redone;
  // Yjs Item.keep: set on everything an undo manager still refers to, so cleanup neither merges it
  // away nor throws its content out.
  bool keep = false;
};

struct Gc {
  ID id;
  std::uint32_t len = 0;
};

struct Skip {
  ID id;
  std::uint32_t len = 0;
};

using Struct = std::variant<std::monostate, Item, Gc, Skip>;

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

}
