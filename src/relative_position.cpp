// yjs/src/utils/RelativePosition.js
#include "ycpp/relative_position.hpp"

#include <cstdint>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/content.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/item.hpp"
#include "ycpp/json.hpp"

namespace ycpp {

namespace {

ID last_id(const Item& item) {
  return ID{item.id.client, item.id.clock + content_length(item.content) - 1};
}


void write_id(Encoder& encoder, const ID& id) {
  encoder.write_var_uint(id.client);
  encoder.write_var_uint(id.clock);
}

std::optional<ID> read_id(Decoder& decoder) {
  const std::expected<std::uint64_t, Error> client = decoder.read_var_uint();
  if (!client.has_value()) {
    return std::nullopt;
  }
  const std::expected<std::uint64_t, Error> clock = decoder.read_var_uint();
  if (!clock.has_value() || *clock > 0xffffffffull) {
    return std::nullopt;
  }
  return ID{*client, static_cast<std::uint32_t>(*clock)};
}

std::optional<ID> json_id(const Any& value) {
  if (value.kind() != AnyKind::map) {
    return std::nullopt;
  }
  std::optional<std::uint64_t> client;
  std::optional<std::uint32_t> clock;
  for (const auto& entry : value.as_map().entries) {
    if (entry.second.kind() != AnyKind::integer || entry.second.as_integer() < 0) {
      return std::nullopt;
    }
    const std::int64_t number = entry.second.as_integer();
    if (entry.first == "client") {
      client = static_cast<std::uint64_t>(number);
    } else if (entry.first == "clock") {
      if (number > 0xffffffffll) {
        return std::nullopt;
      }
      clock = static_cast<std::uint32_t>(number);
    }
  }
  if (!client.has_value() || !clock.has_value()) {
    return std::nullopt;
  }
  return ID{*client, *clock};
}

const Any* find_field(const Any& value, std::string_view key) {
  for (const auto& entry : value.as_map().entries) {
    if (entry.first == key) {
      return &entry.second;
    }
  }
  return nullptr;
}

}

std::optional<RelativePosition> Doc::relative_position(std::optional<ID> parent,
                                                       std::string_view name,
                                                       std::size_t index,
                                                       std::int32_t assoc) const {
  RelativePosition position;
  position.assoc = assoc;
  if (parent.has_value()) {
    position.type = parent;
  } else {
    position.tname = std::pmr::string(name, memory_);
  }
  const Container* box = parent.has_value() ? find_container(parent, {}) : find_root(name);
  std::uint64_t remaining = index;
  if (assoc < 0) {
    if (remaining == 0) {
      return position;
    }
    --remaining;
  }
  Slot cursor = box == nullptr ? no_slot : box->start;
  while (cursor != no_slot) {
    const Item* item = store_.item_at_slot(cursor);
    if (item == nullptr) {
      break;
    }
    if (!item->deleted && content_countable(item->content)) {
      const std::uint32_t length = content_length(item->content);
      if (length > remaining) {
        position.item =
            ID{item->id.client, item->id.clock + static_cast<std::uint32_t>(remaining)};
        return position;
      }
      remaining -= length;
    }
    if (item->right == no_slot && assoc < 0) {
      position.item = last_id(*item);
      return position;
    }
    cursor = item->right;
  }
  return position;
}

std::optional<AbsolutePosition> Doc::absolute_position(const RelativePosition& position,
                                                       bool follow_undone) const {
  AbsolutePosition absolute;
  absolute.assoc = position.assoc;
  if (position.item.has_value()) {
    const ID right_id = *position.item;
    if (store_.state_of(right_id.client) <= right_id.clock) {
      return std::nullopt;
    }
    // followUndoneDeletions: an undone character is not where its deleted struct sits any more, but
    // where the item the undo wrote in its place sits.
    RedoneWalk walk;
    if (follow_undone) {
      walk = follow_redone(right_id);
    } else {
      walk.item = store_.item_containing(right_id);
      walk.diff = walk.item == nullptr ? 0 : right_id.clock - walk.item->id.clock;
    }
    const Item* right = walk.item;
    if (right == nullptr) {
      return std::nullopt;
    }
    const ParentItem* item_parent = std::get_if<ParentItem>(&right->parent);
    const ParentKey* key_parent = std::get_if<ParentKey>(&right->parent);
    if (item_parent != nullptr) {
      absolute.parent = item_parent->id;
    } else if (key_parent != nullptr) {
      absolute.name = std::pmr::string(key_parent->key, memory_);
    } else {
      return std::nullopt;
    }
    const Item* type_item = item_parent == nullptr ? nullptr : store_.item_at(item_parent->id);
    const bool type_alive = item_parent == nullptr || (type_item != nullptr && !type_item->deleted);
    if (type_alive) {
      absolute.index = right->deleted || !content_countable(right->content)
                           ? 0
                           : walk.diff + (position.assoc >= 0 ? 0u : 1u);
      for (Slot cursor = right->left; cursor != no_slot;) {
        const Item* item = store_.item_at_slot(cursor);
        if (item == nullptr) {
          break;
        }
        if (!item->deleted && content_countable(item->content)) {
          absolute.index += content_length(item->content);
        }
        cursor = item->left;
      }
    }
    return absolute;
  }
  if (position.tname.has_value()) {
    absolute.name = std::pmr::string(*position.tname, memory_);
    const Container* box = find_root(*position.tname);
    absolute.index = position.assoc >= 0 && box != nullptr ? box->length : 0;
    return absolute;
  }
  if (!position.type.has_value()) {
    return std::nullopt;
  }
  const ID type_id = *position.type;
  if (store_.state_of(type_id.client) <= type_id.clock) {
    return std::nullopt;
  }
  const Item* item = store_.item_containing(type_id);
  if (follow_undone) {
    item = follow_redone(type_id).item;
  }
  if (item == nullptr || std::get_if<ContentType>(&item->content) == nullptr) {
    return std::nullopt;
  }
  absolute.parent = item->id;
  const Container* box = find_container(item->id, {});
  absolute.index = position.assoc >= 0 && box != nullptr ? box->length : 0;
  return absolute;
}

std::vector<byte> encode_relative_position(const RelativePosition& position,
                                           std::pmr::memory_resource* memory) {
  Encoder encoder(memory);
  if (position.item.has_value()) {
    encoder.write_uint8(0);
    write_id(encoder, *position.item);
  } else if (position.tname.has_value()) {
    encoder.write_uint8(1);
    encoder.write_var_string(*position.tname);
  } else if (position.type.has_value()) {
    encoder.write_uint8(2);
    write_id(encoder, *position.type);
  } else {
    return {};
  }
  encoder.write_var_int(position.assoc);
  const std::span<const byte> bytes = encoder.bytes();
  return std::vector<byte>(bytes.begin(), bytes.end());
}

std::optional<RelativePosition> decode_relative_position(std::span<const byte> bytes,
                                                         std::pmr::memory_resource* memory) {
  Decoder decoder(bytes, memory);
  const std::expected<byte, Error> tag = decoder.read_uint8();
  if (!tag.has_value()) {
    return std::nullopt;
  }
  RelativePosition position;
  switch (*tag) {
    case 0: {
      std::optional<ID> item = read_id(decoder);
      if (!item.has_value()) {
        return std::nullopt;
      }
      position.item = item;
      break;
    }
    case 1: {
      std::expected<std::pmr::string, Error> name = decoder.read_var_string();
      if (!name.has_value()) {
        return std::nullopt;
      }
      position.tname = std::move(*name);
      break;
    }
    case 2: {
      std::optional<ID> type = read_id(decoder);
      if (!type.has_value()) {
        return std::nullopt;
      }
      position.type = type;
      break;
    }
    default:
      return std::nullopt;
  }
  // Yjs reads the association only when the buffer has content left.
  if (!decoder.done()) {
    const std::expected<std::int64_t, Error> assoc = decoder.read_var_int();
    if (!assoc.has_value() || *assoc < INT32_MIN || *assoc > INT32_MAX) {
      return std::nullopt;
    }
    position.assoc = static_cast<std::int32_t>(*assoc);
  }
  return position;
}

std::string relative_position_to_json(const RelativePosition& position) {
  std::string json = "{";
  const auto add = [&json](std::string_view name, const std::string& value) {
    if (json.size() > 1) {
      json += ',';
    }
    json += to_json_string(name);
    json += ':';
    json += value;
  };
  const auto id_json = [](const ID& id) {
    return std::string("{\"client\":") + std::to_string(id.client) + ",\"clock\":" +
           std::to_string(id.clock) + "}";
  };
  if (position.type.has_value()) {
    add("type", id_json(*position.type));
  }
  if (position.tname.has_value()) {
    add("tname", to_json_string(*position.tname));
  }
  if (position.item.has_value()) {
    add("item", id_json(*position.item));
  }
  add("assoc", std::to_string(position.assoc));
  json += '}';
  return json;
}

std::optional<RelativePosition> relative_position_from_json(std::string_view json,
                                                            std::pmr::memory_resource* memory) {
  std::expected<Any, Error> parsed = parse_json(json, memory);
  if (!parsed.has_value() || parsed->kind() != AnyKind::map) {
    return std::nullopt;
  }
  RelativePosition position;
  if (const Any* type = find_field(*parsed, "type"); type != nullptr) {
    std::optional<ID> id = json_id(*type);
    if (!id.has_value()) {
      return std::nullopt;
    }
    position.type = id;
  }
  if (const Any* name = find_field(*parsed, "tname"); name != nullptr) {
    if (name->kind() != AnyKind::string) {
      return std::nullopt;
    }
    position.tname = std::pmr::string(name->as_string(), memory);
  }
  if (const Any* item = find_field(*parsed, "item"); item != nullptr) {
    std::optional<ID> id = json_id(*item);
    if (!id.has_value()) {
      return std::nullopt;
    }
    position.item = id;
  }
  if (const Any* assoc = find_field(*parsed, "assoc"); assoc != nullptr) {
    if (assoc->kind() != AnyKind::integer || assoc->as_integer() < INT32_MIN ||
        assoc->as_integer() > INT32_MAX) {
      return std::nullopt;
    }
    position.assoc = static_cast<std::int32_t>(assoc->as_integer());
  }
  return position;
}

}
