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

// Handle into a StructStore: which client's array, which index in it. Pointers cannot be used,
// the arrays move when a client gains structs.
struct ItemRef {
  std::uint32_t client_index = 0;
  std::uint32_t struct_index = 0;

  bool operator==(const ItemRef&) const = default;
};

}
