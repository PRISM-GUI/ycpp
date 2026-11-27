// yjs/src/utils/encoding.js writeClientsStructs, readClientsStructRefs and writeStateAsUpdate
#include "ycpp/update.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <variant>

#include "ycpp/content.hpp"
#include "ycpp/json.hpp"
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

// Counts recorded by a validating read and replayed by the delivering one: a stream update is read
// twice, and without this the same megabyte of text would be scanned and copied both times.
struct TextUnits {
  explicit TextUnits(std::pmr::memory_resource* memory) : counts(memory) {}

  std::pmr::vector<std::uint32_t> counts;
  std::size_t next = 0;
  bool record = false;
};

std::expected<Content, Error> read_content(Decoder& decoder, std::uint8_t kind,
                                           TextUnits* units = nullptr) {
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
      std::pmr::vector<Any> values(decoder.memory());
      for (std::uint64_t index = 0; index < *count; ++index) {
        auto text = decoder.read_var_string();
        if (!text) {
          return std::unexpected(text.error());
        }
        // ContentJSON.write sends an undefined value as the literal `undefined`.
        if (std::string_view(*text) == "undefined") {
          values.push_back(Any{});
          continue;
        }
        auto value = parse_json(*text, decoder.memory());
        if (!value) {
          return std::unexpected(value.error());
        }
        values.push_back(std::move(*value));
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
      if (units == nullptr) {
        auto text = decoder.read_var_string_counted();
        if (!text) {
          return std::unexpected(text.error());
        }
        return Content{ContentString{std::move(text->text), text->utf16_length}};
      }
      const auto text = decoder.read_var_string_view_unchecked();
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
        return Content{ContentString{std::pmr::string(decoder.memory()), *counted}};
      }
      if (units->next >= units->counts.size()) {
        return std::unexpected(Error::malformed);
      }
      const std::uint32_t counted = units->counts[units->next++];
      return Content{ContentString{std::pmr::string(*text, decoder.memory()), counted}};
    }
    case 5: {
      auto text = decoder.read_var_string();
      if (!text) {
        return std::unexpected(text.error());
      }
      auto json = parse_json(*text, decoder.memory());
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
      auto text = decoder.read_var_string();
      if (!text) {
        return std::unexpected(text.error());
      }
      auto json = parse_json(*text, decoder.memory());
      if (!json) {
        return std::unexpected(json.error());
      }
      return Content{Boxed<ContentFormat>(ContentFormat{std::move(*key), std::move(*json)},
                                          decoder.memory())};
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
      if (*count == 0) {
        return Content{std::in_place_type<ContentAny>};
      }
      if (*count == 1) {
        auto value = decoder.read_any();
        if (!value) {
          return std::unexpected(value.error());
        }
        return Content{std::in_place_type<ContentAny>, std::move(*value)};
      }
      std::pmr::vector<Any> values(decoder.memory());
      for (std::uint64_t index = 0; index < *count; ++index) {
        auto value = decoder.read_any();
        if (!value) {
          return std::unexpected(value.error());
        }
        values.push_back(std::move(*value));
      }
      return Content{std::in_place_type<ContentAny>, std::move(values)};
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
      return Content{Boxed<ContentDoc>(ContentDoc{std::move(*guid), std::move(*options)},
                                       decoder.memory())};
    }
    default:
      return std::unexpected(Error::malformed);
  }
}

std::expected<Struct, Error> read_struct(Decoder& decoder, std::uint64_t client, std::uint32_t clock,
                                         KeyPool& keys, TextUnits* units = nullptr) {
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
  std::optional<std::string_view> parent_sub;
  if ((*info & (origin_bit | right_origin_bit)) == 0) {
    const auto parent_info = decoder.read_var_uint();
    if (!parent_info) {
      return std::unexpected(parent_info.error());
    }
    if (*parent_info == 1) {
      auto key = decoder.read_var_string_view();
      if (!key) {
        return std::unexpected(key.error());
      }
      parent = ParentKey{keys.intern(*key)};
    } else {
      auto id = read_id(decoder);
      if (!id) {
        return std::unexpected(id.error());
      }
      parent = ParentItem{*id};
    }
    if ((*info & parent_sub_bit) != 0) {
      auto sub = decoder.read_var_string_view();
      if (!sub) {
        return std::unexpected(sub.error());
      }
      parent_sub = keys.intern(*sub);
    }
  }

  auto content = read_content(decoder, kind, units);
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

// readClientsStructRefs keeps the last block for a client: its clientRefs Map overwrites.
// Sorting original positions keeps that order without stable_sort's temporary buffer.
void keep_last_client_block(StructStore& store) {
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

struct ContentWriter {
  Encoder& encoder;
  std::uint32_t offset;

  void operator()(const ContentDeleted& value) const {
    encoder.write_var_uint(value.len - offset);
  }

  void operator()(const ContentJson& value) const {
    encoder.write_var_uint(value.values.size() - offset);
    for (std::size_t index = offset; index < value.values.size(); ++index) {
      const Any& element = value.values[index];
      // ContentJSON.write: undefined goes out as the literal `undefined`, everything else as its
      // JSON.stringify text.
      encoder.write_var_string(element.kind() == AnyKind::undefined ? std::string_view("undefined")
                                                                   : std::string_view(to_json(element)));
    }
  }

  void operator()(const ContentBinary& value) const {
    encoder.write_var_uint8_array(value.bytes);
  }

  void operator()(const ContentString& value) const {
    if (offset == 0) {
      encoder.write_var_string(value.text);
    } else {
      encoder.write_var_string(utf16_tail(value.text, offset));
    }
  }

  void operator()(const ContentEmbed& value) const { encoder.write_var_string(to_json(value.embed)); }

  void operator()(const Boxed<ContentFormat>& value) const {
    encoder.write_var_string((*value).key);
    encoder.write_var_string(to_json((*value).value));
  }

  void operator()(const ContentType& value) const {
    encoder.write_var_uint(value.type_ref);
    if (value.type_ref == xml_element_ref || value.type_ref == xml_hook_ref) {
      encoder.write_var_string(value.node_name);
    }
  }

  void operator()(const ContentAny& value) const {
    encoder.write_var_uint(value.size() - offset);
    for (std::size_t index = offset; index < value.size(); ++index) {
      encoder.write_any(value[index]);
    }
  }

  void operator()(const Boxed<ContentDoc>& value) const {
    encoder.write_var_string((*value).guid);
    encoder.write_any((*value).options);
  }
};

// Item.write, GC.write and Skip.write from a `clock` that may sit inside the struct: the origin and
// the content both start at the offset. `decoded` writes the struct the way it comes back off the
// wire, which drops the parent key of a struct that has an origin: yjs re-encodes a state through
// its update merger whenever pending structs exist, and a re-decoded struct carries no parent.
void write_struct(Encoder& encoder, const Struct& value, std::uint32_t offset = 0,
                  bool decoded = false) {
  if (const auto* gc = std::get_if<Gc>(&value)) {
    encoder.write_uint8(gc_ref);
    encoder.write_var_uint(gc->len - offset);
    return;
  }
  if (const auto* skip = std::get_if<Skip>(&value)) {
    encoder.write_uint8(skip_ref);
    encoder.write_var_uint(skip->len - offset);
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
  encoder.write_uint8(info);
  if (origin) {
    write_id(encoder, *origin);
  }
  if (item.right_origin) {
    write_id(encoder, *item.right_origin);
  }
  if (!origin && !item.right_origin) {
    if (const auto* key = std::get_if<ParentKey>(&item.parent)) {
      encoder.write_var_uint(1);
      encoder.write_var_string(key->key);
    } else if (const auto* parent = std::get_if<ParentItem>(&item.parent)) {
      encoder.write_var_uint(0);
      write_id(encoder, parent->id);
    }
    if (parent_key) {
      encoder.write_var_string(*item.parent_sub);
    }
  }
  std::visit(ContentWriter{encoder, offset}, item.content);
}

}

namespace {

// One read of the whole update. With a sink every struct is handed over as it is read, straight
// from the decoder, so the caller never holds a store-sized copy of it.
std::expected<DeleteSet, Error> read_update(std::span<const byte> data,
                                            std::pmr::memory_resource* memory, KeyPool& keys,
                                            StructSink sink, void* context,
                                            std::span<const std::uint8_t> keep = {},
                                            std::pmr::vector<std::uint64_t>* block_clients = nullptr,
                                            TextUnits* units = nullptr) {
  Decoder decoder(data, memory);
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
    // Recorded for every block, empty ones included: the keep-last mask is indexed by wire block.
    if (block_clients != nullptr) {
      block_clients->push_back(*client);
    }
    // A block of a client that a later block repeats is still read (the bytes must be well formed)
    // but never handed to the sink: readClientsStructRefs keys its refs by client.
    const bool apply_block = keep.empty() || (index < keep.size() && keep[index] != 0);
    for (std::uint64_t struct_index = 0; struct_index < *struct_count; ++struct_index) {
      auto value = read_struct(decoder, *client, static_cast<std::uint32_t>(*clock), keys, units);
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
  auto deletes = DeleteSet::decode(decoder);
  if (!deletes) {
    return std::unexpected(deletes.error());
  }
  return std::move(*deletes);
}

// Consecutive structs of one client arrive together; the blocks are sorted once at the end.
void collect_struct(void* context, Struct& value, bool first_of_block) {
  StructStore& store = *static_cast<StructStore*>(context);
  if (first_of_block) {
    store.begin_block(struct_client(value));
  }
  store.append(std::move(value));
}

}

std::expected<DecodedUpdate, Error> decode_update(std::span<const byte> data,
                                                  std::pmr::memory_resource* memory) {
  DecodedUpdate update{StructStore(memory), DeleteSet(memory), KeyPool(memory)};
  auto deletes = read_update(data, memory, update.keys, collect_struct, &update.store);
  if (!deletes) {
    return std::unexpected(deletes.error());
  }
  update.deletes = std::move(*deletes);
  keep_last_client_block(update.store);
  return update;
}

// One flag per client block: 1 when the block is the last one its client names in this update.
// Blocks are visited in wire order, so sorting them by client (and by position for equal clients)
// and clearing all but the last of each run is the same rule readClientsStructRefs applies with a map.
std::pmr::vector<std::uint8_t> last_blocks(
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

std::expected<DeleteSet, Error> stream_update(std::span<const byte> data,
                                              std::pmr::memory_resource* memory, StructSink sink,
                                              void* context) {
  KeyPool keys(memory);
  std::pmr::vector<std::uint64_t> block_clients(memory);
  TextUnits units(memory);
  units.record = true;
  auto checked = read_update(data, memory, keys, nullptr, nullptr, {}, &block_clients, &units);
  if (!checked) {
    return std::unexpected(checked.error());
  }
  // The second read interns the same key strings, so the pool is filled once, and replays the text
  // counts the first read took so no string is scanned twice.
  units.record = false;
  units.next = 0;
  return read_update(data, memory, keys, sink, context, last_blocks(block_clients, memory),
                     nullptr, &units);
}

namespace {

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

}

void write_state_as_update(Encoder& encoder, const StructStore& store, const DeleteSet& deletes,
                           const StateVector& state, std::span<const Struct> pending) {
  // writeClientsStructs sends higher client ids first, whatever order the store holds them in.
  std::pmr::vector<OutBlock> blocks(encoder.memory());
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

  std::pmr::vector<OutBlock> writing(encoder.memory());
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
  encoder.write_var_uint(writing.size());
  // Yjs writes the clients from the highest down; `blocks` is already ascending, so the reversed
  // list needs no second sort of its own.
  for (auto block = writing.rbegin(); block != writing.rend(); ++block) {
    const std::size_t stored =
        block->entry != nullptr && block->start < block->entry->structs.size()
            ? block->entry->structs.size() - block->start
            : 0;
    encoder.write_var_uint(block->pending.size() + stored + (block->has_filler ? 1 : 0));
    encoder.write_var_uint(block->client);
    const bool from_store = stored != 0;
    const Struct& first = from_store ? block->entry->structs[block->start] : block->pending.front();
    const std::uint32_t clock = std::max(state.get(block->client), struct_clock(first));
    encoder.write_var_uint(clock);
    write_struct(encoder, first, clock - struct_clock(first), decoded);
    for (std::size_t index = block->start + 1; from_store && index < block->start + stored; ++index) {
      write_struct(encoder, block->entry->structs[index], 0, decoded);
    }
    if (block->has_filler) {
      write_struct(encoder, block->filler);
    }
    for (std::size_t index = from_store ? 0 : 1; index < block->pending.size(); ++index) {
      write_struct(encoder, block->pending[index], index == 0 ? block->pending_offset : 0, decoded);
    }
  }
  deletes.encode(encoder);
}

void encode_update(Encoder& encoder, const DecodedUpdate& update) {
  write_state_as_update(encoder, update.store, update.deletes, StateVector(encoder.memory()));
}

}
