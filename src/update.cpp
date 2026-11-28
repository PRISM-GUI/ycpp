// yjs/src/utils/encoding.js writeClientsStructs, readClientsStructRefs and writeStateAsUpdate. The
// struct reader/writer itself is shared with v2 through src/update_shared.hpp.
#include "ycpp/update.hpp"

#include <cstdint>
#include <limits>
#include <span>
#include <utility>

#include "update_shared.hpp"

namespace ycpp {

std::expected<DecodedUpdate, Error> decode_update(std::span<const byte> data,
                                                  std::pmr::memory_resource* memory) {
  DecodedUpdate update{StructStore(memory), DeleteSet(memory), KeyPool(memory)};
  UpdateDecoderV1 codec(data, memory);
  // A decode is untrusted input too, so the same bound on how many documents it may build applies.
  update_detail::SubdocUnits subdocs(update_detail::subdoc_limit_for(data.size()));
  auto deletes = update_detail::read_update(codec, update.keys, update_detail::collect_struct,
                                            &update.store, {}, nullptr, nullptr,
                                            std::numeric_limits<std::uint64_t>::max(), &subdocs);
  if (!deletes) {
    return std::unexpected(deletes.error());
  }
  update.deletes = std::move(*deletes);
  update_detail::keep_last_client_block(update.store);
  return update;
}

std::expected<DeleteSet, Error> stream_update(std::span<const byte> data,
                                              std::pmr::memory_resource* memory, StructSink sink,
                                              void* context) {
  return update_detail::stream_update_codec<UpdateDecoderV1>(data, memory, sink, context);
}

void write_state_as_update(Encoder& encoder, const StructStore& store, const DeleteSet& deletes,
                           const StateVector& state, std::span<const Struct> pending) {
  UpdateEncoderV1 codec(encoder);
  update_detail::write_state_as_update(codec, store, deletes, state, pending);
}

void encode_update(Encoder& encoder, const DecodedUpdate& update) {
  write_state_as_update(encoder, update.store, update.deletes, StateVector(encoder.memory()));
}

}
