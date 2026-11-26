// JSON.parse as yjs uses it when reading Content{JSON,Embed,Format}
#pragma once

#include <expected>
#include <memory_resource>
#include <string_view>

#include "ycpp/any.hpp"
#include "ycpp/error.hpp"

namespace ycpp {

// Strict RFC 8259 text to an Any, the way JSON.parse followed by JSON.stringify round-trips it.
// Nesting deeper than max_any_depth and any deviation from the grammar are Error::malformed.
std::expected<Any, Error> parse_json(std::string_view text,
                                     std::pmr::memory_resource* memory =
                                         std::pmr::new_delete_resource());

}
