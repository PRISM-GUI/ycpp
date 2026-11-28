#pragma once

#include <string>

namespace ycpp {

// A number as JavaScript's String() writes it: shortest round-trip digits, no exponent below 1e21,
// "NaN" and "Infinity" for the values JSON has no form for. Defined next to the JSON writer, which
// shares the digits (dragonbox, not std::to_chars: older macOS and Cortex-M lack or pay for it).
std::string js_number_string(double value);

}  // namespace ycpp
