#pragma once

namespace ycpp {

enum class Error {
  truncated,
  malformed,
  unsupported,
  // A local value is nested deeper than the decoder accepts, so peers would refuse it.
  too_deep,
  // The local client's 32-bit clock space is full: a peer can fill it by sending structs under our
  // id with clocks near the top, so the write is refused instead of aborting the process.
  clock_exhausted,
};

}
