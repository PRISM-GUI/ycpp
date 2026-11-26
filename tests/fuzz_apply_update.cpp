// yjs/src/utils/encoding.js applyUpdate: whatever a peer sends must leave the receiver usable.
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/map.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  const std::span<const ycpp::byte> update(reinterpret_cast<const ycpp::byte*>(data), size);

  ycpp::Doc doc(1, true);
  if (!doc.apply_update(update).has_value()) {
    return 0;
  }

  // Applying the same update twice must change nothing: the second call is what a peer that
  // redelivers a packet does, and a receiver that grew on it would diverge for ever.
  const std::vector<ycpp::byte> once = doc.encode_state_as_update();
  doc.apply_update(update);
  if (doc.encode_state_as_update() != once) {
    __builtin_trap();
  }

  // The whole read side has to survive the state a hostile update produced.
  (void)doc.state_vector();
  (void)doc.to_json("root");
  ycpp::MapRef map = doc.map("root");
  (void)map.get("a");
  (void)map.size();
  (void)map.set("probe", ycpp::Any{1});
  (void)map.to_json();
  return 0;
}
