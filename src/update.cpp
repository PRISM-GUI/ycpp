// yjs/src/utils/encoding.js writeClientsStructs, readClientsStructRefs and writeStateAsUpdate
#include "ycpp/update.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <variant>

#include "ycpp/utf8.hpp"

namespace ycpp {

namespace {

constexpr std::uint64_t max_clock = std::numeric_limits<std::uint32_t>::max();
constexpr std::uint8_t origin_bit = 0x80;
constexpr std::uint8_t right_origin_bit = 0x40;
constexpr std::uint8_t parent_sub_bit = 0x20;
constexpr std::uint8_t content_ref_mask = 0x1f;
constexpr std::uint8_t gc_ref = 0;
constexpr std::uint8_t skip_ref = 10;

std::expected<std::uint32_t, Error> read_u32(Decoder& decoder) {
  const auto value = decoder.read_var_uint();
  if (!value) {
    return std::unexpected(value.error());
  }
  if (*value > max_clock) {
    return std::unexpected(Error::malformed);
  }
  return static_cast<std::uint32_t>(*value);
}

std::expected<ID, Error> read_id(Decoder& decoder) {
  const auto client = decoder.read_var_uint();
  if (!client) {
    return std::unexpected(client.error());
  }
  const auto clock = read_u32(decoder);
  if (!clock) {
    return std::unexpected(clock.error());
  }
  return ID{*client, *clock};
}

void write_id(Encoder& encoder, ID id) {
  encoder.write_var_uint(id.client);
  encoder.write_var_uint(id.clock);
}

std::expected<Content, Error> read_content(Decoder& decoder, std::uint8_t kind) {
  switch (kind) {
    case 1: {
      const auto len = read_u32(decoder);
      if (!len) {
        return std::unexpected(len.error());
      }
      return Content{ContentDeleted{*len}};
    }
    case 2: {
      const auto count = decoder.read_var_uint();
      if (!count) {
        return std::unexpected(count.error());
      }
      std::pmr::vector<std::pmr::string> values(decoder.memory());
      for (std::uint64_t index = 0; index < *count; ++index) {
        auto text = decoder.read_var_string();
        if (!text) {
          return std::unexpected(text.error());
        }
        values.push_back(std::move(*text));
      }
      return Content{ContentJson{std::move(values)}};
    }
    case 3: {
      auto bytes = decoder.read_var_uint8_array();
      if (!bytes) {
        return std::unexpected(bytes.error());
      }
      return Content{ContentBinary{std::move(*bytes)}};
    }
    case 4: {
      auto text = decoder.read_var_string();
      if (!text) {
        return std::unexpected(text.error());
      }
      const auto length = utf8::utf16_length(*text);
      if (!length) {
        return std::unexpected(Error::malformed);
      }
      return Content{ContentString{std::move(*text), *length}};
    }
    case 5: {
      auto json = decoder.read_var_string();
      if (!json) {
        return std::unexpected(json.error());
      }
      return Content{ContentEmbed{std::move(*json)}};
    }
    case 6: {
      auto key = decoder.read_var_string();
      if (!key) {
        return std::unexpected(key.error());
      }
      auto json = decoder.read_var_string();
      if (!json) {
        return std::unexpected(json.error());
      }
      return Content{ContentFormat{std::move(*key), std::move(*json)}};
    }
    case 7: {
      const auto type_ref = read_u32(decoder);
      if (!type_ref) {
        return std::unexpected(type_ref.error());
      }
      ContentType type{*type_ref, std::pmr::string(decoder.memory())};
      if (*type_ref == xml_element_ref || *type_ref == xml_hook_ref) {
        auto name = decoder.read_var_string();
        if (!name) {
          return std::unexpected(name.error());
        }
        type.node_name = std::move(*name);
      }
      return Content{std::move(type)};
    }
    case 8: {
      const auto count = decoder.read_var_uint();
      if (!count) {
        return std::unexpected(count.error());
      }
      std::pmr::vector<Any> values(decoder.memory());
      for (std::uint64_t index = 0; index < *count; ++index) {
        auto value = decoder.read_any();
        if (!value) {
          return std::unexpected(value.error());
        }
        values.push_back(std::move(*value));
      }
      return Content{ContentAny{std::move(values)}};
    }
    case 9: {
      auto guid = decoder.read_var_string();
      if (!guid) {
        return std::unexpected(guid.error());
      }
      auto options = decoder.read_any();
      if (!options) {
        return std::unexpected(options.error());
      }
      return Content{ContentDoc{std::move(*guid), std::move(*options)}};
    }
    default:
      return std::unexpected(Error::malformed);
  }
}

std::expected<Struct, Error> read_struct(Decoder& decoder, std::uint64_t client, std::uint32_t clock) {
  const auto info = decoder.read_uint8();
  if (!info) {
    return std::unexpected(info.error());
  }
  const std::uint8_t kind = *info & content_ref_mask;
  if (kind == gc_ref || kind == skip_ref) {
    const auto len = read_u32(decoder);
    if (!len) {
      return std::unexpected(len.error());
    }
    const ID id{client, clock};
    if (kind == gc_ref) {
      return Struct{Gc{id, *len}};
    }
    return Struct{Skip{id, *len}};
  }

  std::optional<ID> origin;
  std::optional<ID> right_origin;
  if ((*info & origin_bit) != 0) {
    auto id = read_id(decoder);
    if (!id) {
      return std::unexpected(id.error());
    }
    origin = *id;
  }
  if ((*info & right_origin_bit) != 0) {
    auto id = read_id(decoder);
    if (!id) {
      return std::unexpected(id.error());
    }
    right_origin = *id;
  }

  Parent parent;
  std::optional<std::pmr::string> parent_sub;
  if ((*info & (origin_bit | right_origin_bit)) == 0) {
    const auto parent_info = decoder.read_var_uint();
    if (!parent_info) {
      return std::unexpected(parent_info.error());
    }
    if (*parent_info == 1) {
      auto key = decoder.read_var_string();
      if (!key) {
        return std::unexpected(key.error());
      }
      parent = ParentKey{std::move(*key)};
    } else {
      auto id = read_id(decoder);
      if (!id) {
        return std::unexpected(id.error());
      }
      parent = ParentItem{*id};
    }
    if ((*info & parent_sub_bit) != 0) {
      auto sub = decoder.read_var_string();
      if (!sub) {
        return std::unexpected(sub.error());
      }
      parent_sub = std::move(*sub);
    }
  }

  auto content = read_content(decoder, kind);
  if (!content) {
    return std::unexpected(content.error());
  }
  return Struct{Item{ID{client, clock}, std::move(origin), std::move(right_origin), std::move(parent),
                     std::move(parent_sub), std::move(*content)}};
}

// readClientsStructRefs keeps the last block for a client: its clientRefs Map overwrites.
void store_client(StructStore& store, StructStore::ClientStructs entry) {
  const std::uint64_t client = entry.client;
  const auto existing =
      std::find_if(store.clients.begin(), store.clients.end(),
                   [client](const StructStore::ClientStructs& value) { return value.client == client; });
  if (existing == store.clients.end()) {
    store.clients.push_back(std::move(entry));
  } else {
    *existing = std::move(entry);
  }
}

std::uint32_t struct_clock(const Struct& value) {
  if (const auto* item = std::get_if<Item>(&value)) {
    return item->id.clock;
  }
  if (const auto* gc = std::get_if<Gc>(&value)) {
    return gc->id.clock;
  }
  return std::get<Skip>(value).id.clock;
}struct ContentWriter {
  Encoder& encoder;

  void operator()(const ContentDeleted& value) const {
    encoder.write_var_uint(value.len);
  }

  void operator()(const ContentJson& value) const {
    encoder.write_var_uint(value.values.size());
    for (const std::pmr::string& text : value.values) {
      encoder.write_var_string(text);
    }
  }

  void operator()(const ContentBinary& value) const {
    encoder.write_var_uint8_array(value.bytes);
  }

  void operator()(const ContentString& value) const {
    encoder.write_var_string(value.text);
  }

  void operator()(const ContentEmbed& value) const {
    encoder.write_var_string(value.json);
  }

  void operator()(const ContentFormat& value) const {
    encoder.write_var_string(value.key);
    encoder.write_var_string(value.json);
  }

  void operator()(const ContentType& value) const {
    encoder.write_var_uint(value.type_ref);
    if (value.type_ref == xml_element_ref || value.type_ref == xml_hook_ref) {
      encoder.write_var_string(value.node_name);
    }
  }

  void operator()(const ContentAny& value) const {
    encoder.write_var_uint(value.values.size());
    for (const Any& item : value.values) {
      encoder.write_any(item);
    }
  }

  void operator()(const ContentDoc& value) const {
    encoder.write_var_string(value.guid);
    encoder.write_any(value.options);
  }
};

void write_struct(Encoder& encoder, const Struct& value) {
  if (const auto* gc = std::get_if<Gc>(&value)) {
    encoder.write_uint8(gc_ref);
    encoder.write_var_uint(gc->len);
    return;
  }
  if (const auto* skip = std::get_if<Skip>(&value)) {
    encoder.write_uint8(skip_ref);
    encoder.write_var_uint(skip->len);
    return;
  }

  const Item& item = std::get<Item>(value);
  std::uint8_t info = static_cast<std::uint8_t>(content_kind(item.content));
  if (item.origin) {
    info |= origin_bit;
  }
  if (item.right_origin) {
    info |= right_origin_bit;
  }
  if (item.parent_sub) {
    info |= parent_sub_bit;
  }
  encoder.write_uint8(info);
  if (item.origin) {
    write_id(encoder, *item.origin);
  }
  if (item.right_origin) {
    write_id(encoder, *item.right_origin);
  }
  if (!item.origin && !item.right_origin) {
    if (const auto* key = std::get_if<ParentKey>(&item.parent)) {
      encoder.write_var_uint(1);
      encoder.write_var_string(key->key);
    } else if (const auto* parent = std::get_if<ParentItem>(&item.parent)) {
      encoder.write_var_uint(0);
      write_id(encoder, parent->id);
    }
    if (item.parent_sub) {
      encoder.write_var_string(*item.parent_sub);
    }
  }
  std::visit(ContentWriter{encoder}, item.content);
}

}

std::expected<DecodedUpdate, Error> decode_update(std::span<const byte> data,
                                                  std::pmr::memory_resource* memory) {
  Decoder decoder(data, memory);
  DecodedUpdate update{StructStore(memory), DeleteSet(memory)};

  const auto client_count = decoder.read_var_uint();
  if (!client_count) {
    return std::unexpected(client_count.error());
  }
  for (std::uint64_t index = 0; index < *client_count; ++index) {
    const auto struct_count = decoder.read_var_uint();
    if (!struct_count) {
      return std::unexpected(struct_count.error());
    }
    const auto client = decoder.read_var_uint();
    if (!client) {
      return std::unexpected(client.error());
    }
    auto clock = decoder.read_var_uint();
    if (!clock) {
      return std::unexpected(clock.error());
    }
    if (*clock > max_clock) {
      return std::unexpected(Error::malformed);
    }

    StructStore::ClientStructs entry{*client, std::pmr::vector<Struct>(memory)};
    for (std::uint64_t struct_index = 0; struct_index < *struct_count; ++struct_index) {
      auto value = read_struct(decoder, *client, static_cast<std::uint32_t>(*clock));
      if (!value) {
        return std::unexpected(value.error());
      }
      entry.structs.push_back(std::move(*value));
      const std::uint64_t end = *clock + struct_length(entry.structs.back());
      if (end > max_clock) {
        return std::unexpected(Error::malformed);
      }
      *clock = end;
    }
    if (!entry.structs.empty()) {
      store_client(update.store, std::move(entry));
    }
  }

  auto deletes = DeleteSet::decode(decoder);
  if (!deletes) {
    return std::unexpected(deletes.error());
  }
  update.deletes = std::move(*deletes);
  return update;
}

void encode_update(Encoder& encoder, const DecodedUpdate& update) {
  // writeClientsStructs sends higher client ids first, whatever order the store holds them in.
  std::pmr::vector<const StructStore::ClientStructs*> order(encoder.memory());
  order.reserve(update.store.clients.size());
  for (const StructStore::ClientStructs& entry : update.store.clients) {
    if (!entry.structs.empty()) {
      order.push_back(&entry);
    }
  }
  std::sort(order.begin(), order.end(), [](const StructStore::ClientStructs* lhs,
                                          const StructStore::ClientStructs* rhs) {
    return lhs->client > rhs->client;
  });

  encoder.write_var_uint(order.size());
  for (const StructStore::ClientStructs* entry : order) {
    encoder.write_var_uint(entry->structs.size());
    encoder.write_var_uint(entry->client);
    encoder.write_var_uint(struct_clock(entry->structs.front()));
    for (const Struct& value : entry->structs) {
      write_struct(encoder, value);
    }
  }
  update.deletes.encode(encoder);
}

}
