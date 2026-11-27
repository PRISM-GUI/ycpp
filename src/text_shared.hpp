// The attribute helpers and the container lookups shared by src/text.cpp and src/text_cleanup.cpp.
#pragma once

#include <optional>
#include <string_view>

#include "ycpp/any.hpp"
#include "ycpp/content.hpp"
#include "ycpp/id.hpp"
#include "ycpp/item.hpp"

namespace ycpp::text_detail {

AnyMap map_with(std::pmr::memory_resource* memory);

const Any* attr_get(const AnyMap& attributes, std::string_view key);
void attr_set(AnyMap& attributes, std::string_view key, const Any& value,
              std::pmr::memory_resource* memory);
void attr_erase(AnyMap& attributes, std::string_view key);

// Yjs reads a missing attribute as null, and null as "no attribute"; both compare equal.
bool same_attr(const AnyMap& attributes, std::string_view key, const Any& value);

bool is_format(const Content& content);
bool countable(const Item& item);

// The container an item was written into: its parent item, or the root name.
std::optional<ID> item_parent_id(const Item& item);
std::string_view item_root_key(const Item& item);

}  // namespace ycpp::text_detail
