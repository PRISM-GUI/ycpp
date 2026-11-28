// yjs/src/utils/encoding.js writeClientsStructs, readClientsStructRefs and writeStateAsUpdate,
// yjs/src/utils/UpdateEncoder.js Item.write and UpdateDecoder.js readItemContent, DeleteSet.js
// writeDeleteSet/readDeleteSet. The codec type supplies the v1 or v2 field encoding, so the struct
// reader and writer exist once.
#pragma once

#include <algorithm>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ycpp/config.hpp"
#include "ycpp/content.hpp"
#if YCPP_FEATURE_SUBDOC
#include "ycpp/doc.hpp"
#endif
#include "ycpp/delete_set.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/error.hpp"
#include "ycpp/index.hpp"
#include "ycpp/item.hpp"
#include "ycpp/json.hpp"
#include "ycpp/update.hpp"
#include "ycpp/utf8.hpp"
#include "ycpp/update_codec.hpp"

namespace ycpp {
class Doc;
namespace update_detail {

inline constexpr std::uint64_t max_clock = std::numeric_limits<std::uint32_t>::max();
inline constexpr std::uint8_t origin_bit = 0x80;
inline constexpr std::uint8_t right_origin_bit = 0x40;
inline constexpr std::uint8_t parent_sub_bit = 0x20;
inline constexpr std::uint8_t content_ref_mask = 0x1f;
inline constexpr std::uint8_t gc_ref = 0;
inline constexpr std::uint8_t skip_ref = 10;

// A v2 update's run-length streams repeat their last value for ever, and a run count is a wire
// varuint, so a few bytes can claim 2^31 structs and make the reader append them until memory runs
// out. The total read per update is therefore bounded by the update's own size: measured over the v2
// fixtures and the crdt-benchmarks B1-B4/T2 documents the worst legitimate ratio is 0.20 structs per
// byte (10k random single-character inserts), and a Skip costs about one byte, so 4 leaves a wide
// margin. The fixed allowance keeps a tiny but valid update working.
inline constexpr std::uint64_t max_structs_per_byte = 4;
inline constexpr std::uint64_t max_structs_allowance = 64;

inline std::uint64_t struct_limit_for(std::size_t bytes) {
  return max_structs_allowance + max_structs_per_byte * static_cast<std::uint64_t>(bytes);
}

// A subdocument on the wire costs a whole Doc, so the validating read only walks its guid and options
// and the delivering read builds a bounded number of them, the same way struct_limit_for bounds
// structs. A ContentDoc is about 45 bytes on the wire (a 36-character uuid guid and an empty options
// map), so a budget of one document per 32 bytes covers a legitimate update of nothing but
// subdocuments with room to spare, while a tiny update still cannot ask for thousands of documents.
inline constexpr std::size_t max_subdocs_allowance = 64;
inline constexpr std::size_t bytes_per_subdoc = 32;

inline std::size_t subdoc_limit_for(std::size_t bytes) {
  return max_subdocs_allowance + bytes / bytes_per_subdoc;
}

struct SubdocUnits {
  explicit SubdocUnits(std::size_t limit, Doc* owner = nullptr) : limit(limit), owner(owner) {}

  std::size_t limit;
  std::size_t built = 0;
  bool build = true;
  Doc* owner = nullptr;
  std::uint32_t serial = 0;

  // The client id the next wire subdocument carries until its parent adopts it, when it takes the
  // parent's own id (Yjs: subdoc.clientID = doc.clientID).
  std::uint64_t take_client_id();
};

template <class Codec>
inline std::expected<Codec, Error> make_update_decoder(std::span<const byte> data,
                                                       std::pmr::memory_resource* m);

template <>
inline std::expected<UpdateDecoderV1, Error> make_update_decoder<UpdateDecoderV1>(
    std::span<const byte> data, std::pmr::memory_resource* m) {
  return UpdateDecoderV1(data, m);
}

template <>
inline std::expected<UpdateDecoderV2, Error> make_update_decoder<UpdateDecoderV2>(
    std::span<const byte> data, std::pmr::memory_resource* m) {
  return UpdateDecoderV2::create(data, m);
}

template <class Codec>
std::expected<std::uint32_t, Error> read_u32(Codec& codec) {
  auto value = codec.read_raw_var_uint();
  if (!value) {
    return std::unexpected(value.error());
  }
  if (*value > max_clock) {
    return std::unexpected(Error::malformed);
  }
  return static_cast<std::uint32_t>(*value);
}

template <class Codec>
std::expected<ID, Error> read_id(Codec& codec) {
  const auto client = codec.read_raw_var_uint();
  if (!client) {
    return std::unexpected(client.error());
  }
  const auto clock = read_u32(codec);
  if (!clock) {
    return std::unexpected(clock.error());
  }
  return ID{*client, *clock};
}

// Counts recorded by a validating read and replayed by the delivering one: a stream update is read
// twice, and without this the same megabyte of text would be scanned and copied both times.
struct TextUnits {
  explicit TextUnits(std::pmr::memory_resource* memory) : counts(memory) {}

  std::pmr::vector<std::uint32_t> counts;
  std::size_t next = 0;
  bool record = false;
};

#if YCPP_FEATURE_SUBDOC
inline std::uint64_t SubdocUnits::take_client_id() {
  // Derived from the document reading the update, never from process-wide state. Without a document
  // (decode_update) a plain counter still keeps two subdocuments of one update apart.
  if (owner == nullptr) {
    return ++serial;
  }
  return owner->next_subdoc_client_id();
}

// Yjs ContentDoc.createDocFromOpts. The options a peer writes carry gc and autoLoad; shouldLoad is
// ORed in exactly as Yjs does, so a wire subdocument with autoLoad loads itself.
inline std::shared_ptr<Doc> make_wire_subdoc(std::string_view guid, const Any& options,
                                             std::pmr::memory_resource* memory,
                                             SubdocUnits* units) {
  bool gc = true;
  bool auto_load = false;
  bool should_load = false;
  if (options.kind() == AnyKind::map) {
    for (const auto& [key, value] : options.as_map().entries) {
      if (value.kind() != AnyKind::boolean) {
        continue;
      }
      if (key == "gc") {
        gc = value.as_bool();
      } else if (key == "autoLoad") {
        auto_load = value.as_bool();
      } else if (key == "shouldLoad") {
        should_load = value.as_bool();
      }
    }
  }
  const std::uint64_t client = units == nullptr ? 0 : units->take_client_id();
  std::shared_ptr<Doc> doc = std::make_shared<Doc>(client, gc, memory);
  doc->set_guid(guid);
  doc->set_auto_load(auto_load);
  doc->set_should_load(should_load || auto_load);
  return doc;
}
#endif

template <class Codec>
std::expected<Content, Error> read_content(Codec& codec, std::uint8_t kind,
                                           TextUnits* units = nullptr,
                                           SubdocUnits* subdocs = nullptr) {
  switch (kind) {
    case 1: {
      const auto len = codec.read_len();
      if (!len) {
        return std::unexpected(len.error());
      }
      if (*len > max_clock) {
        return std::unexpected(Error::malformed);
      }
      return Content{ContentDeleted{static_cast<std::uint32_t>(*len)}};
    }
    case 2: {
      const auto count = codec.read_len();
      if (!count) {
        return std::unexpected(count.error());
      }
      std::pmr::vector<Any> values(codec.memory());
      for (std::uint64_t index = 0; index < *count; ++index) {
        auto text = codec.read_string();
        if (!text) {
          return std::unexpected(text.error());
        }
        // ContentJSON.write sends an undefined value as the literal `undefined`.
        if (std::string_view(*text) == "undefined") {
          values.push_back(Any{});
          continue;
        }
        auto value = parse_json(*text, codec.memory());
        if (!value) {
          return std::unexpected(value.error());
        }
        values.push_back(std::move(*value));
      }
      return Content{ContentJson{std::move(values)}};
    }
    case 3: {
      auto bytes = codec.read_buf();
      if (!bytes) {
        return std::unexpected(bytes.error());
      }
      return Content{ContentBinary{std::move(*bytes)}};
    }
    case 4: {
      if (units == nullptr) {
        auto text = codec.read_string_counted();
        if (!text) {
          return std::unexpected(text.error());
        }
        return Content{ContentString{std::move(text->text), text->utf16_length}};
      }
      const auto text = codec.read_string_view_unchecked();
      if (!text) {
        return std::unexpected(text.error());
      }
      if (units->record) {
        const std::optional<std::uint32_t> counted = utf8::utf16_length(*text);
        if (!counted.has_value()) {
          return std::unexpected(Error::malformed);
        }
        units->counts.push_back(*counted);
        // The struct is thrown away after validation; its length is all the clock accounting needs.
        return Content{ContentString{std::pmr::string(codec.memory()), *counted}};
      }
      if (units->next >= units->counts.size()) {
        return std::unexpected(Error::malformed);
      }
      const std::uint32_t counted = units->counts[units->next++];
      return Content{ContentString{std::pmr::string(*text, codec.memory()), counted}};
    }
    case 5: {
      auto json = codec.read_json();
      if (!json) {
        return std::unexpected(json.error());
      }
      return Content{ContentEmbed{std::move(*json)}};
    }
    case 6: {
      auto key = codec.read_key();
      if (!key) {
        return std::unexpected(key.error());
      }
      auto json = codec.read_json();
      if (!json) {
        return std::unexpected(json.error());
      }
      return Content{Boxed<ContentFormat>(ContentFormat{std::move(*key), std::move(*json)},
                                         codec.memory())};
    }
    case 7: {
      const auto type_ref = codec.read_type_ref();
      if (!type_ref) {
        return std::unexpected(type_ref.error());
      }
      ContentType type{*type_ref, std::pmr::string(codec.memory())};
      if (*type_ref == xml_element_ref || *type_ref == xml_hook_ref) {
        // YXmlElement/YXmlHook write their node name with writeKey, which is a keyClock entry in v2.
        auto name = codec.read_key();
        if (!name) {
          return std::unexpected(name.error());
        }
        type.node_name = std::move(*name);
      }
      return Content{std::move(type)};
    }
    case 8: {
      const auto count = codec.read_len();
      if (!count) {
        return std::unexpected(count.error());
      }
      if (*count == 0) {
        return Content{std::in_place_type<ContentAny>};
      }
      if (*count == 1) {
        auto value = codec.read_any();
        if (!value) {
          return std::unexpected(value.error());
        }
        return Content{std::in_place_type<ContentAny>, std::move(*value)};
      }
      std::pmr::vector<Any> values(codec.memory());
      for (std::uint64_t index = 0; index < *count; ++index) {
        auto value = codec.read_any();
        if (!value) {
          return std::unexpected(value.error());
        }
        values.push_back(std::move(*value));
      }
      return Content{std::in_place_type<ContentAny>, std::move(values)};
    }
    case 9: {
      auto guid = codec.read_string();
      if (!guid) {
        return std::unexpected(guid.error());
      }
      auto options = codec.read_any();
      if (!options) {
        return std::unexpected(options.error());
      }
#if YCPP_FEATURE_SUBDOC
      if (subdocs != nullptr) {
        // Both passes count, so an update that would build too many documents is refused by the
        // validating pass and never reaches the store.
        if (subdocs->built >= subdocs->limit) {
          return std::unexpected(Error::malformed);
        }
        ++subdocs->built;
      }
      if (subdocs != nullptr && !subdocs->build) {
        return Content{Boxed<ContentDoc>(
            ContentDoc{std::move(*guid), std::move(*options), nullptr}, codec.memory())};
      }
      std::shared_ptr<Doc> doc = make_wire_subdoc(*guid, *options, codec.memory(), subdocs);
      return Content{Boxed<ContentDoc>(
          ContentDoc{std::move(*guid), std::move(*options), std::move(doc)}, codec.memory())};
#else
      (void)subdocs;
      return Content{Boxed<ContentDoc>(
          ContentDoc{std::move(*guid), std::move(*options), nullptr}, codec.memory())};
#endif
    }
    default:
      return std::unexpected(Error::malformed);
  }
}

// The struct body after its info byte, which the lazy reader has already taken to tell a Skip from a
// struct.
template <class Codec>
std::expected<Struct, Error> read_struct_body(Codec& codec, std::uint8_t info, std::uint64_t client,
                                              std::uint32_t clock, KeyPool& keys,
                                              TextUnits* units, SubdocUnits* subdocs = nullptr) {
  const std::uint8_t kind = info & content_ref_mask;
  if (kind == gc_ref) {
    const auto len = codec.read_len();
    if (!len) {
      return std::unexpected(len.error());
    }
    if (*len > max_clock) {
      return std::unexpected(Error::malformed);
    }
    return Struct{Gc{ID{client, clock}, static_cast<std::uint32_t>(*len)}};
  }
  if (kind == skip_ref) {
    // Skip.write writes its length with the raw varuint, not writeLen.
    const auto len = codec.read_raw_var_uint();
    if (!len) {
      return std::unexpected(len.error());
    }
    if (*len > max_clock) {
      return std::unexpected(Error::malformed);
    }
    return Struct{Skip{ID{client, clock}, static_cast<std::uint32_t>(*len)}};
  }

  std::optional<ID> origin;
  std::optional<ID> right_origin;
  if ((info & origin_bit) != 0) {
    auto id = codec.read_left_id();
    if (!id) {
      return std::unexpected(id.error());
    }
    origin = *id;
  }
  if ((info & right_origin_bit) != 0) {
    auto id = codec.read_right_id();
    if (!id) {
      return std::unexpected(id.error());
    }
    right_origin = *id;
  }

  Parent parent;
  std::optional<std::string_view> parent_sub;
  if ((info & (origin_bit | right_origin_bit)) == 0) {
    const auto parent_info = codec.read_parent_info();
    if (!parent_info) {
      return std::unexpected(parent_info.error());
    }
    if (*parent_info) {
      auto key = codec.read_string_view();
      if (!key) {
        return std::unexpected(key.error());
      }
      parent = ParentKey{keys.intern(*key)};
    } else {
      auto id = codec.read_left_id();
      if (!id) {
        return std::unexpected(id.error());
      }
      parent = ParentItem{*id};
    }
    if ((info & parent_sub_bit) != 0) {
      auto sub = codec.read_string_view();
      if (!sub) {
        return std::unexpected(sub.error());
      }
      parent_sub = keys.intern(*sub);
    }
  }

  auto content = read_content(codec, kind, units, subdocs);
  if (!content) {
    return std::unexpected(content.error());
  }
  Item item{};
  item.id = ID{client, clock};
  item.origin = std::move(origin);
  item.right_origin = std::move(right_origin);
  item.parent = std::move(parent);
  item.parent_sub = std::move(parent_sub);
  item.content = std::move(*content);
  // Item's constructor sets deleted from its content; a deleted struct arrives already deleted.
  item.deleted = content_kind(item.content) == ContentKind::deleted;
  return Struct{std::move(item)};
}

template <class Codec>
std::expected<Struct, Error> read_struct(Codec& codec, std::uint64_t client, std::uint32_t clock,
                                         KeyPool& keys, TextUnits* units = nullptr,
                                         SubdocUnits* subdocs = nullptr) {
  const auto info = codec.read_info();
  if (!info) {
    return std::unexpected(info.error());
  }
  return read_struct_body(codec, *info, client, clock, keys, units, subdocs);
}

// readClientsStructRefs keeps the last block for a client: its clientRefs Map overwrites.
// Sorting original positions keeps that order without stable_sort's temporary buffer.
inline void keep_last_client_block(StructStore& store) {
  std::pmr::vector<StructStore::ClientStructs>& blocks = store.clients;
  std::pmr::vector<std::size_t> order(blocks.get_allocator().resource());
  order.resize(blocks.size());
  for (std::size_t index = 0; index < order.size(); ++index) {
    order[index] = index;
  }
  std::sort(order.begin(), order.end(), [&blocks](std::size_t lhs, std::size_t rhs) {
    return blocks[lhs].client != blocks[rhs].client ? blocks[lhs].client < blocks[rhs].client
                                                    : lhs < rhs;
  });
  std::pmr::vector<StructStore::ClientStructs> kept(blocks.get_allocator().resource());
  kept.reserve(order.size());
  for (std::size_t position = 0; position < order.size(); ++position) {
    const bool last_of_client =
        position + 1 == order.size() ||
        blocks[order[position + 1]].client != blocks[order[position]].client;
    if (last_of_client) {
      kept.push_back(std::move(blocks[order[position]]));
    } else {
      for (const Slot slot : blocks[order[position]].structs.slots) {
        store.release(slot);
      }
    }
  }
  blocks = std::move(kept);
  store.reindex_clients();
}

template <class Codec>
struct ContentWriter {
  Codec& codec;
  std::uint32_t offset;

  void operator()(const ContentDeleted& value) const {
    codec.write_len(value.len - offset);
  }

  void operator()(const ContentJson& value) const {
    codec.write_len(value.values.size() - offset);
    for (std::size_t index = offset; index < value.values.size(); ++index) {
      const Any& element = value.values[index];
      // ContentJSON.write: undefined goes out as the literal `undefined`, everything else as its
      // JSON.stringify text.
      codec.write_string(element.kind() == AnyKind::undefined
                             ? std::string_view("undefined")
                             : std::string_view(to_json(element)));
    }
  }

  void operator()(const ContentBinary& value) const { codec.write_buf(value.bytes); }

  void operator()(const ContentString& value) const {
    if (offset == 0) {
      codec.write_string(value.text);
    } else {
      codec.write_string(utf16_tail(value.text, offset));
    }
  }

  void operator()(const ContentEmbed& value) const { codec.write_json(value.embed); }

  void operator()(const Boxed<ContentFormat>& value) const {
    codec.write_key((*value).key);
    codec.write_json((*value).value);
  }

  void operator()(const ContentType& value) const {
    codec.write_type_ref(value.type_ref);
    // YXmlElement/YXmlHook write their node name with writeKey, which is a keyClock entry in v2.
    if (value.type_ref == xml_element_ref || value.type_ref == xml_hook_ref) {
      codec.write_key(value.node_name);
    }
  }

  void operator()(const ContentAny& value) const {
    codec.write_len(value.size() - offset);
    for (std::size_t index = offset; index < value.size(); ++index) {
      codec.write_any(value[index]);
    }
  }

  void operator()(const Boxed<ContentDoc>& value) const {
    codec.write_string((*value).guid);
    codec.write_any((*value).options);
  }
};

// Item.write, GC.write and Skip.write from a `clock` that may sit inside the struct: the origin and
// the content both start at the offset. `decoded` writes the struct the way it comes back off the
// wire, which drops the parent key of a struct that has an origin: yjs re-encodes a state through
// its update merger whenever pending structs exist, and a re-decoded struct carries no parent.
template <class Codec>
void write_struct(Codec& codec, const Struct& value, std::uint32_t offset = 0,
                  bool decoded = false) {
  if (const auto* gc = std::get_if<Gc>(&value)) {
    codec.write_info(gc_ref);
    codec.write_len(gc->len - offset);
    return;
  }
  if (const auto* skip = std::get_if<Skip>(&value)) {
    codec.write_info(skip_ref);
    codec.write_raw_var_uint(skip->len - offset);
    return;
  }

  const Item& item = std::get<Item>(value);
  const std::optional<ID> origin =
      offset > 0 ? std::optional<ID>{ID{item.id.client, static_cast<std::uint32_t>(
                                                       item.id.clock + offset - 1)}}
                 : item.origin;
  std::uint8_t info = static_cast<std::uint8_t>(content_kind(item.content));
  if (origin) {
    info |= origin_bit;
  }
  if (item.right_origin) {
    info |= right_origin_bit;
  }
  const bool parent_key = item.parent_sub && !(decoded && (origin || item.right_origin));
  if (parent_key) {
    info |= parent_sub_bit;
  }
  codec.write_info(info);
  if (origin) {
    codec.write_left_id(*origin);
  }
  if (item.right_origin) {
    codec.write_right_id(*item.right_origin);
  }
  if (!origin && !item.right_origin) {
    if (const auto* key = std::get_if<ParentKey>(&item.parent)) {
      codec.write_parent_info(true);
      codec.write_string(key->key);
    } else if (const auto* parent = std::get_if<ParentItem>(&item.parent)) {
      codec.write_parent_info(false);
      codec.write_left_id(parent->id);
    }
    if (parent_key) {
      codec.write_string(*item.parent_sub);
    }
  }
  std::visit(ContentWriter<Codec>{codec, offset}, item.content);
}

template <class Codec>
void write_delete_set(Codec& codec, const DeleteSet& deletes) {
  codec.write_raw_var_uint(deletes.client_count());
  const auto clients = deletes.clients();
  for (auto entry = clients.rbegin(); entry != clients.rend(); ++entry) {
    codec.reset_ds_cur_val();
    codec.write_raw_var_uint(entry->client);
    std::size_t count = 0;
    for (const DeleteRange& range : entry->ranges) {
      count += range.len != 0 ? 1 : 0;
    }
    codec.write_raw_var_uint(count);
    for (const DeleteRange& range : entry->ranges) {
      if (range.len == 0) {
        continue;
      }
      codec.write_ds_clock(range.clock);
      codec.write_ds_len(range.len);
    }
  }
}

template <class Codec>
std::expected<DeleteSet, Error> read_delete_set(Codec& codec) {
  const auto clients = codec.read_raw_var_uint();
  if (!clients) {
    return std::unexpected(clients.error());
  }
  DeleteSet set(codec.memory());
  for (std::uint64_t index = 0; index < *clients; ++index) {
    codec.reset_ds_cur_val();
    const auto client = codec.read_raw_var_uint();
    if (!client) {
      return std::unexpected(client.error());
    }
    const auto count = codec.read_raw_var_uint();
    if (!count) {
      return std::unexpected(count.error());
    }
    std::pmr::vector<DeleteRange>& ranges = set.append_client(*client);
    for (std::uint64_t item = 0; item < *count; ++item) {
      const auto clock = codec.read_ds_clock();
      if (!clock) {
        return std::unexpected(clock.error());
      }
      const auto len = codec.read_ds_len();
      if (!len) {
        return std::unexpected(len.error());
      }
      if (std::uint64_t{*clock} + *len > max_clock) {
        return std::unexpected(Error::malformed);
      }
      ranges.push_back(DeleteRange{*clock, *len});
    }
  }
  set.canonicalize();
  return set;
}

// One read of the whole update. With a sink every struct is handed over as it is read, straight
// from the decoder, so the caller never holds a store-sized copy of it.
template <class Codec>
std::expected<DeleteSet, Error> read_update(Codec& codec, KeyPool& keys, StructSink sink,
                                            void* context,
                                            std::span<const std::uint8_t> keep = {},
                                            std::pmr::vector<std::uint64_t>* block_clients = nullptr,
                                            TextUnits* units = nullptr,
                                            std::uint64_t struct_limit =
                                                std::numeric_limits<std::uint64_t>::max(),
                                            SubdocUnits* subdocs = nullptr) {
  const auto client_count = codec.read_raw_var_uint();
  if (!client_count) {
    return std::unexpected(client_count.error());
  }
  std::uint64_t decoded_structs = 0;
  for (std::uint64_t index = 0; index < *client_count; ++index) {
    const auto struct_count = codec.read_raw_var_uint();
    if (!struct_count) {
      return std::unexpected(struct_count.error());
    }
    if (*struct_count > struct_limit - decoded_structs) {
      return std::unexpected(Error::malformed);
    }
    decoded_structs += *struct_count;
    const auto client = codec.read_client();
    if (!client) {
      return std::unexpected(client.error());
    }
    auto clock = codec.read_raw_var_uint();
    if (!clock) {
      return std::unexpected(clock.error());
    }
    if (*clock > max_clock) {
      return std::unexpected(Error::malformed);
    }
    // Recorded for every block, empty ones included: the keep-last mask is indexed by wire block.
    if (block_clients != nullptr) {
      block_clients->push_back(*client);
    }
    // A block of a client that a later block repeats is still read (the bytes must be well formed)
    // but never handed to the sink: readClientsStructRefs keys its refs by client.
    const bool apply_block = keep.empty() || (index < keep.size() && keep[index] != 0);
    for (std::uint64_t struct_index = 0; struct_index < *struct_count; ++struct_index) {
      auto value =
          read_struct(codec, *client, static_cast<std::uint32_t>(*clock), keys, units, subdocs);
      if (!value) {
        return std::unexpected(value.error());
      }
      const std::uint32_t length = struct_length(*value);
      if (length == 0) {
        // A struct that owns no clock never advances the state, so an update full of them would
        // never converge; Yjs never writes one.
        return std::unexpected(Error::malformed);
      }
      const std::uint64_t end = *clock + length;
      if (end > max_clock) {
        return std::unexpected(Error::malformed);
      }
      *clock = end;
      if (sink != nullptr && apply_block) {
        sink(context, *value, struct_index == 0);
      }
    }
  }
  return read_delete_set(codec);
}

// Consecutive structs of one client arrive together; the blocks are sorted once at the end.
inline void collect_struct(void* context, Struct& value, bool first_of_block) {
  StructStore& store = *static_cast<StructStore*>(context);
  if (first_of_block) {
    store.begin_block(struct_client(value));
  }
  store.append(std::move(value));
}

// One flag per client block: 1 when the block is the last one its client names in this update.
inline std::pmr::vector<std::uint8_t> last_blocks(
    const std::pmr::vector<std::uint64_t>& block_clients, std::pmr::memory_resource* memory) {
  std::pmr::vector<std::pair<std::uint64_t, std::size_t>> order(memory);
  order.reserve(block_clients.size());
  for (std::size_t index = 0; index < block_clients.size(); ++index) {
    order.emplace_back(block_clients[index], index);
  }
  std::sort(order.begin(), order.end());
  std::pmr::vector<std::uint8_t> keep(order.size(), 1, memory);
  for (std::size_t index = 0; index < order.size();) {
    std::size_t next = index + 1;
    while (next < order.size() && order[next].first == order[index].first) {
      ++next;
    }
    for (std::size_t earlier = index; earlier + 1 < next; ++earlier) {
      keep[order[earlier].second] = 0;
    }
    index = next;
  }
  return keep;
}

template <class Codec>
std::expected<DeleteSet, Error> stream_update_codec(std::span<const byte> data,
                                                    std::pmr::memory_resource* memory,
                                                    StructSink sink, void* context,
                                                    Doc* owner = nullptr) {
  KeyPool keys(memory);
  std::pmr::vector<std::uint64_t> block_clients(memory);
  TextUnits units(memory);
  const std::uint64_t struct_limit = struct_limit_for(data.size());
  SubdocUnits subdocs(subdoc_limit_for(data.size()), owner);
  subdocs.build = false;
  units.record = true;
  {
    auto checked = make_update_decoder<Codec>(data, memory);
    if (!checked) {
      return std::unexpected(checked.error());
    }
    auto deletes = read_update(*checked, keys, nullptr, nullptr, {}, &block_clients, &units,
                               struct_limit, &subdocs);
    if (!deletes) {
      return std::unexpected(deletes.error());
    }
  }
  // The second read interns the same key strings, so the pool is filled once, and replays the text
  // counts the first read took so no string is scanned twice.
  units.record = false;
  units.next = 0;
  subdocs.build = true;
  subdocs.built = 0;
  auto checked = make_update_decoder<Codec>(data, memory);
  if (!checked) {
    return std::unexpected(checked.error());
  }
  return read_update(*checked, keys, sink, context, last_blocks(block_clients, memory), nullptr,
                     &units, struct_limit, &subdocs);
}

// One client block as it goes out: its stored structs from `start`, then the structs of that client
// that are still pending integration. Yjs re-sends both in one block.
struct OutBlock {
  std::uint64_t client = 0;
  const StructStore::ClientStructs* entry = nullptr;
  std::size_t start = 0;
  std::span<const Struct> pending;
  // How much of the first pending struct the document already has: mergeUpdatesV2 slices the later
  // copy, so a struct that starts inside the store goes out from the store's end.
  std::uint32_t pending_offset = 0;
  // The hole between the last stored struct and the first pending one, which yjs fills with a Skip.
  Skip filler{};
  bool has_filler = false;
};

template <class Codec>
void write_state_as_update(Codec& codec, const StructStore& store, const DeleteSet& deletes,
                           const StateVector& state, std::span<const Struct> pending) {
  // writeClientsStructs sends higher client ids first, whatever order the store holds them in.
  std::pmr::vector<OutBlock> blocks(codec.memory());
  blocks.reserve(store.clients.size() + 1);
  for (const StructStore::ClientStructs& entry : store.clients) {
    blocks.push_back(OutBlock{entry.client, &entry, 0, {}});
  }
  std::sort(blocks.begin(), blocks.end(),
            [](const OutBlock& lhs, const OutBlock& rhs) { return lhs.client < rhs.client; });
  for (std::size_t begin = 0; begin < pending.size();) {
    std::size_t end = begin;
    const std::uint64_t client = struct_client(pending[begin]);
    while (end < pending.size() && struct_client(pending[end]) == client) {
      ++end;
    }
    const auto position = std::lower_bound(
        blocks.begin(), blocks.end(), client,
        [](const OutBlock& block, std::uint64_t value) { return block.client < value; });
    if (position != blocks.end() && position->client == client) {
      position->pending = pending.subspan(begin, end - begin);
    } else {
      blocks.insert(position, OutBlock{client, nullptr, 0, pending.subspan(begin, end - begin)});
    }
    begin = end;
  }

  std::pmr::vector<OutBlock> writing(codec.memory());
  writing.reserve(blocks.size());
  for (OutBlock& block : blocks) {
    // What the document itself holds for this client: pending structs below it are already there,
    // and one that starts inside it goes out sliced, as mergeUpdatesV2 slices the later copy.
    const std::uint64_t stored_end =
        block.entry != nullptr && !block.entry->structs.empty()
            ? std::uint64_t{struct_clock(block.entry->structs.back())} +
                  struct_length(block.entry->structs.back())
            : 0;
    const std::uint64_t known = std::max<std::uint64_t>(state.get(block.client), stored_end);
    while (!block.pending.empty()) {
      const Struct& head = block.pending.front();
      const std::uint64_t end = std::uint64_t{struct_clock(head)} + struct_length(head);
      if (end <= known) {
        block.pending = block.pending.subspan(1);
        continue;
      }
      if (struct_clock(head) < known) {
        block.pending_offset = static_cast<std::uint32_t>(known - struct_clock(head));
      }
      break;
    }
    if (block.entry != nullptr && !block.entry->structs.empty()) {
      const Struct& last = block.entry->structs.back();
      if (std::uint64_t{struct_clock(last)} + struct_length(last) > state.get(block.client)) {
        // writeStructs: the peer's clock may sit inside the first struct that is sent, so that
        // struct goes out with an offset instead of whole. findIndexSS bisects: a sync stream sends
        // a diff per update, so a walk from the first struct would be quadratic in the document.
        const std::uint32_t clock = std::max(state.get(block.client),
                                            struct_clock(block.entry->structs.front()));
        block.start = struct_index_at(*block.entry, clock);
      } else {
        block.entry = nullptr;
      }
    }
    const std::size_t stored =
        block.entry != nullptr && block.start < block.entry->structs.size()
            ? block.entry->structs.size() - block.start
            : 0;
    if (stored != 0 && !block.pending.empty()) {
      const Struct& last = block.entry->structs.back();
      const std::uint64_t end = std::uint64_t{struct_clock(last)} + struct_length(last);
      const std::uint64_t next = struct_clock(block.pending.front());
      if (end < next) {
        block.filler = Skip{ID{block.client, static_cast<std::uint32_t>(end)},
                            static_cast<std::uint32_t>(next - end)};
        block.has_filler = true;
      }
    }
    if (stored != 0 || !block.pending.empty()) {
      writing.push_back(block);
    }
  }
  // With pending structs yjs merges the state through its update merger, which re-decodes every
  // struct it writes, so the store is written as the wire would read it back.
  const bool decoded = !pending.empty();
  codec.write_raw_var_uint(writing.size());
  // Yjs writes the clients from the highest down; `blocks` is already ascending, so the reversed
  // list needs no second sort of its own.
  for (auto block = writing.rbegin(); block != writing.rend(); ++block) {
    const std::size_t stored =
        block->entry != nullptr && block->start < block->entry->structs.size()
            ? block->entry->structs.size() - block->start
            : 0;
    codec.write_raw_var_uint(block->pending.size() + stored + (block->has_filler ? 1 : 0));
    codec.write_client(block->client);
    const bool from_store = stored != 0;
    const Struct& first = from_store ? block->entry->structs[block->start] : block->pending.front();
    const std::uint32_t clock = std::max(state.get(block->client), struct_clock(first));
    codec.write_raw_var_uint(clock);
    write_struct(codec, first, clock - struct_clock(first), decoded);
    for (std::size_t index = block->start + 1; from_store && index < block->start + stored; ++index) {
      write_struct(codec, block->entry->structs[index], 0, decoded);
    }
    if (block->has_filler) {
      write_struct(codec, block->filler);
    }
    for (std::size_t index = from_store ? 0 : 1; index < block->pending.size(); ++index) {
      write_struct(codec, block->pending[index], index == 0 ? block->pending_offset : 0, decoded);
    }
  }
  write_delete_set(codec, deletes);
}

}
}