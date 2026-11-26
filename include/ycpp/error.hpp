#pragma once

namespace ycpp {

enum class Error {
  truncated,
  malformed,
  unsupported,
  // A local value is nested deeper than the decoder accepts, so peers would refuse it.
  too_deep,
};

}
