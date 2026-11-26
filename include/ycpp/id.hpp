// yjs/src/utils/ID.js
#pragma once

#include <cstdint>

namespace ycpp {

struct ID {
  std::uint64_t client = 0;
  std::uint32_t clock = 0;

  bool operator==(const ID&) const = default;
};

}
