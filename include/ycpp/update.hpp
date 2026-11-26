// yjs/src/utils/encoding.js writeClientsStructs, readClientsStructRefs and writeStateAsUpdate
#pragma once

#include <cstddef>
#include <expected>
#include <memory_resource>
#include <span>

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

// writeStateAsUpdate: only what a peer that already has `state` is missing.
void write_state_as_update(Encoder& encoder, const StructStore& store, const DeleteSet& deletes,
                           const StateVector& state);

}
