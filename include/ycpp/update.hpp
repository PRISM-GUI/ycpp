// yjs/src/utils/encoding.js writeClientsStructs, readClientsStructRefs and writeStateAsUpdate
#pragma once

#include <cstddef>
#include <expected>
#include <memory_resource>
#include <span>
#include <vector>

#include "ycpp/delete_set.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/error.hpp"
#include "ycpp/index.hpp"
#include "ycpp/state_vector.hpp"
#include "ycpp/store.hpp"

namespace ycpp {

// A v1 update split the way Yjs writes it: the structs of every client, then the delete set.
struct DecodedUpdate {
  StructStore store;
  DeleteSet deletes;
  // The key strings the decoded items point at, so that a struct read off the wire owns its keys
  // without a string per item.
  KeyPool keys;
};

std::expected<DecodedUpdate, Error> decode_update(
    std::span<const byte> data, std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

void encode_update(Encoder& encoder, const DecodedUpdate& update);

// Hands each struct of an update to `sink` as it is read: applying a full state then never holds a
// second copy of the document. `first_of_block` is true for the first struct of a client block,
// since one client may appear twice and Yjs keeps only its last block. The bytes are proved well
// formed by a first pass, so a corrupt update reaches no struct at all. Returns the delete set.
using StructSink = void (*)(void* context, Struct& value, bool first_of_block);

std::expected<DeleteSet, Error> stream_update(std::span<const byte> data,
                                              std::pmr::memory_resource* memory, StructSink sink,
                                              void* context);

// writeStateAsUpdate: only what a peer that already has `state` is missing. `pending` holds the
// structs of an update that could not integrate yet (Yjs's store.pendingStructs), sorted by client
// and clock with overlaps resolved; Yjs re-encodes them in the state it sends, after the client's
// own structs.
void write_state_as_update(Encoder& encoder, const StructStore& store, const DeleteSet& deletes,
                           const StateVector& state, std::span<const Struct> pending = {});

// Update encoding v2: same structs, with the clock, key and length streams run-length encoded
// (yjs/src/utils/UpdateEncoder.js UpdateEncoderV2). Decoding is untrusted input, so every wire count
// is validated before it is used. The document-side entry points are Doc::encode_state_as_update_v2
// and Doc::apply_update_v2.
std::expected<std::vector<byte>, Error> merge_updates_v2(
    std::span<const std::span<const byte>> updates);

// The v1 forms of the same functions: yjs mergeUpdates and encodeStateVectorFromUpdate. The state
// vector encoding is the same for both formats.
std::expected<std::vector<byte>, Error> merge_updates(
    std::span<const std::span<const byte>> updates);

std::expected<std::vector<byte>, Error> encode_state_vector_from_update(std::span<const byte> update);

// Yrs Update::get_update: the part of one update a peer at `state` is missing, as a v1 update.
std::expected<std::vector<byte>, Error> get_update(std::span<const byte> update,
                                                   std::span<const byte> state);

std::expected<std::vector<byte>, Error> encode_state_vector_from_update_v2(
    std::span<const byte> update);

std::expected<std::vector<byte>, Error> convert_update_v1_to_v2(std::span<const byte> update);

std::expected<std::vector<byte>, Error> convert_update_v2_to_v1(std::span<const byte> update);

}
