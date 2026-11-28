// yjs/src/utils/Snapshot.js
#include "ycpp/snapshot.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <span>
#include <utility>
#include <vector>

#include "ycpp/content.hpp"
#include "ycpp/delete_set.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/item.hpp"
#include "ycpp/state_vector.hpp"
#include "ycpp/store.hpp"
#include "ycpp/update.hpp"

namespace ycpp {

namespace {

DeleteSet copy_delete_set(const DeleteSet& source, std::pmr::memory_resource* memory) {
  DeleteSet copy(memory);
  for (const std::uint64_t client : source.client_order()) {
    std::pmr::vector<DeleteRange>& ranges = copy.append_client(client);
    for (const DeleteRange& range : source.ranges(client)) {
      ranges.push_back(range);
    }
  }
  copy.canonicalize();
  return copy;
}

// equalDeleteSets: both sets are canonical, so this is a per-client range comparison.
bool same_delete_sets(const DeleteSet& left, const DeleteSet& right) {
  if (left.client_count() != right.client_count()) {
    return false;
  }
  const std::span<const DeleteClient> left_clients = left.clients();
  const std::span<const DeleteClient> right_clients = right.clients();
  for (std::size_t index = 0; index < left_clients.size(); ++index) {
    const std::span<const DeleteRange> a = left_clients[index].ranges;
    const std::span<const DeleteRange> b = right_clients[index].ranges;
    if (left_clients[index].client != right_clients[index].client || a.size() != b.size() ||
        !std::equal(a.begin(), a.end(), b.begin())) {
      return false;
    }
  }
  return true;
}

std::vector<byte> bytes_of(const Encoder& encoder) {
  const std::span<const byte> bytes = encoder.bytes();
  return {bytes.begin(), bytes.end()};
}

// DSEncoderV2: each clock is a delta from the previous range of the client, each length one lower.
void write_delete_set_v2(Encoder& encoder, const DeleteSet& deletes) {
  encoder.write_var_uint(deletes.client_count());
  const std::span<const DeleteClient> clients = deletes.clients();
  for (auto entry = clients.rbegin(); entry != clients.rend(); ++entry) {
    std::uint32_t current = 0;
    encoder.write_var_uint(entry->client);
    encoder.write_var_uint(entry->ranges.size());
    for (const DeleteRange& range : entry->ranges) {
      encoder.write_var_uint(range.clock - current);
      encoder.write_var_uint(range.len - 1);
      // dsCurrVal follows the end of the range, not its start: Yjs DSEncoderV2.writeDSLen adds it.
      current = range.clock + range.len;
    }
  }
}

std::expected<DeleteSet, Error> read_delete_set_v2(Decoder& decoder) {
  const std::expected<std::uint64_t, Error> count = decoder.read_var_uint();
  if (!count.has_value()) {
    return std::unexpected(count.error());
  }
  constexpr std::uint64_t max_clock = std::numeric_limits<std::uint32_t>::max();
  DeleteSet set(decoder.memory());
  for (std::uint64_t index = 0; index < *count; ++index) {
    const std::expected<std::uint64_t, Error> client = decoder.read_var_uint();
    const std::expected<std::uint64_t, Error> ranges = decoder.read_var_uint();
    if (!client.has_value() || !ranges.has_value()) {
      return std::unexpected(!client.has_value() ? client.error() : ranges.error());
    }
    std::pmr::vector<DeleteRange>& target = set.append_client(*client);
    std::uint64_t current = 0;
    for (std::uint64_t item = 0; item < *ranges; ++item) {
      const std::expected<std::uint64_t, Error> delta = decoder.read_var_uint();
      const std::expected<std::uint64_t, Error> len = decoder.read_var_uint();
      if (!delta.has_value() || !len.has_value()) {
        return std::unexpected(!delta.has_value() ? delta.error() : len.error());
      }
      const std::uint64_t clock = current + *delta;
      const std::uint64_t length = *len + 1;
      if (clock > max_clock || clock + length > max_clock) {
        return std::unexpected(Error::malformed);
      }
      target.push_back(DeleteRange{static_cast<std::uint32_t>(clock),
                                   static_cast<std::uint32_t>(length)});
      current = clock + length;
    }
  }
  set.canonicalize();
  return set;
}

Struct copy_struct(const Struct& value, std::pmr::memory_resource* memory) {
  const auto* item = std::get_if<Item>(&value);
  if (item == nullptr) {
    return value;
  }
  Item copy = *item;
  copy.content = content_suffix(item->content, 0, memory);
  copy.left = no_slot;
  copy.right = no_slot;
  return copy;
}

Struct truncated_struct(const Struct& value, std::uint32_t len, std::pmr::memory_resource* memory) {
  if (const auto* item = std::get_if<Item>(&value)) {
    Item copy = *item;
    copy.content = content_prefix(item->content, len, memory);
    copy.left = no_slot;
    copy.right = no_slot;
    return copy;
  }
  if (const auto* gc = std::get_if<Gc>(&value)) {
    return Gc{gc->id, len};
  }
  if (const auto* skip = std::get_if<Skip>(&value)) {
    return Skip{skip->id, len};
  }
  return Struct{};
}

// The structs of `block` a client had written at `clock`: its whole history up to the snapshot, with
// the struct the clock falls inside cut down to it.
void copy_prefix(const StructStore::ClientStructs& block, std::uint32_t clock,
                 std::pmr::memory_resource* memory, StructStore& target) {
  for (const Struct& value : block.structs) {
    const std::uint32_t start = struct_clock(value);
    if (start >= clock) {
      return;
    }
    const std::uint32_t end = start + struct_length(value);
    if (end <= clock) {
      target.insert(copy_struct(value, memory));
      continue;
    }
    target.insert(truncated_struct(value, clock - start, memory));
    return;
  }
}

}  // namespace

Snapshot empty_snapshot(std::pmr::memory_resource* memory) {
  return Snapshot{DeleteSet(memory), StateVector(memory)};
}

bool equal_snapshots(const Snapshot& left, const Snapshot& right) {
  if (left.sv.size() != right.sv.size()) {
    return false;
  }
  const std::span<const std::pair<std::uint64_t, std::uint32_t>> entries = left.sv.entries();
  for (const std::pair<std::uint64_t, std::uint32_t>& entry : entries) {
    if (right.sv.get(entry.first) != entry.second) {
      return false;
    }
  }
  return same_delete_sets(left.ds, right.ds);
}

std::vector<byte> encode_snapshot(const Snapshot& snapshot, std::pmr::memory_resource* memory) {
  Encoder encoder(memory);
  snapshot.ds.encode(encoder);
  snapshot.sv.encode(encoder);
  return bytes_of(encoder);
}

std::vector<byte> encode_snapshot_v2(const Snapshot& snapshot, std::pmr::memory_resource* memory) {
  Encoder encoder(memory);
  write_delete_set_v2(encoder, snapshot.ds);
  snapshot.sv.encode(encoder);
  return bytes_of(encoder);
}

std::expected<Snapshot, Error> decode_snapshot(std::span<const byte> bytes,
                                               std::pmr::memory_resource* memory) {
  Decoder decoder(bytes, memory);
  std::expected<DeleteSet, Error> deletes = DeleteSet::decode(decoder);
  if (!deletes.has_value()) {
    return std::unexpected(deletes.error());
  }
  std::expected<StateVector, Error> state = StateVector::decode(decoder);
  if (!state.has_value()) {
    return std::unexpected(state.error());
  }
  // A snapshot is exactly its two halves: trailing bytes mean the input is not one.
  if (!decoder.done()) {
    return std::unexpected(Error::malformed);
  }
  return Snapshot{std::move(*deletes), std::move(*state)};
}

std::expected<Snapshot, Error> decode_snapshot_v2(std::span<const byte> bytes,
                                                  std::pmr::memory_resource* memory) {
  Decoder decoder(bytes, memory);
  std::expected<DeleteSet, Error> deletes = read_delete_set_v2(decoder);
  if (!deletes.has_value()) {
    return std::unexpected(deletes.error());
  }
  std::expected<StateVector, Error> state = StateVector::decode(decoder);
  if (!state.has_value()) {
    return std::unexpected(state.error());
  }
  if (!decoder.done()) {
    return std::unexpected(Error::malformed);
  }
  return Snapshot{std::move(*deletes), std::move(*state)};
}

bool is_visible(const Item& item, const Snapshot* snapshot) {
  if (snapshot == nullptr) {
    return !item.deleted;
  }
  return snapshot->sv.get(item.id.client) > item.id.clock && !snapshot->ds.contains(item.id);
}

bool snapshot_contains_update(const Snapshot& snapshot, std::span<const byte> update) {
  std::expected<DecodedUpdate, Error> decoded = decode_update(update);
  if (!decoded.has_value()) {
    return false;
  }
  for (const StructStore::ClientStructs& block : decoded->store.clients) {
    for (const Struct& value : block.structs) {
      const std::uint64_t end = std::uint64_t{struct_clock(value)} + struct_length(value);
      if (end > snapshot.sv.get(block.client)) {
        return false;
      }
    }
  }
  DeleteSet merged = copy_delete_set(snapshot.ds, std::pmr::new_delete_resource());
  merged.merge(decoded->deletes);
  return same_delete_sets(snapshot.ds, merged);
}

bool snapshot_contains_update_v2(const Snapshot& snapshot, std::span<const byte> update) {
  std::expected<std::vector<byte>, Error> converted = convert_update_v2_to_v1(update);
  if (!converted.has_value()) {
    return false;
  }
  return snapshot_contains_update(snapshot, *converted);
}

Snapshot Doc::snapshot() const {
  StateVector state = state_vector();
  return Snapshot{copy_delete_set(deletes(), memory_), std::move(state)};
}

std::expected<void, Error> create_doc_from_snapshot(const Doc& origin, const Snapshot& snapshot,
                                                    Doc& target) {
  // Yjs refuses a garbage-collected source: a restored struct may have lost its content.
  if (origin.gc()) {
    return std::unexpected(Error::unsupported);
  }
  StructStore scratch(target.memory());
  for (const std::pair<std::uint64_t, std::uint32_t>& entry : snapshot.sv.entries()) {
    if (entry.second == 0) {
      continue;
    }
    const StructStore::ClientStructs* block = origin.store_.find(entry.first);
    if (block == nullptr) {
      continue;
    }
    copy_prefix(*block, entry.second, origin.memory(), scratch);
  }
  Encoder encoder(target.memory());
  write_state_as_update(encoder, scratch, snapshot.ds, StateVector(target.memory()));
  return target.apply_update(encoder.bytes());
}

}
