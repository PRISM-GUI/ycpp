// yjs/src/utils/ID.js
#pragma once

#include <cstdint>

namespace ycpp {

struct ID {
  std::uint64_t client = 0;
  std::uint32_t clock = 0;

  bool operator==(const ID&) const = default;
};

// A struct's place in the document's arena. Items link to each other by slot: one indexed load
// instead of a client lookup plus a chunk walk.
using Slot = std::uint32_t;
inline constexpr Slot no_slot = 0xffffffffu;

}
