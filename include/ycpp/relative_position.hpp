// yjs/src/utils/RelativePosition.js
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/encoding.hpp"
#include "ycpp/id.hpp"

namespace ycpp {

// A position that survives edits elsewhere in the document: Yjs RelativePosition. It names the item
// it sits in, or the type itself when it sits at one of its ends, and which side of that character it
// sticks to.
struct RelativePosition {
  // A nested type's id: the type item that holds it.
  std::optional<ID> type;
  // A root type's name. Exactly one of `type`, `tname` and `item` names the target.
  std::optional<std::pmr::string> tname;
  // The item the position points into, and its clock inside that item is implied: Yjs writes the id
  // of the character itself.
  std::optional<ID> item;
  // Yjs assoc: below zero sticks to the character before the position, zero and above to the one
  // after. Yjs's tests use -1, 0 and 1; values outside are preserved but test as >= 0.
  std::int32_t assoc = 0;

  bool operator==(const RelativePosition&) const = default;
};

// A relative position resolved against one document's current state: Yjs AbsolutePosition.
struct AbsolutePosition {
  std::optional<ID> parent;
  std::pmr::string name;
  std::size_t index = 0;
  std::int32_t assoc = 0;
};

// The wire form of writeRelativePosition / readRelativePosition: a scope tag and the id or root name,
// then the association as a varint. Decoding untrusted bytes never allocates from a wire count and
// refuses a truncated or malformed position with nullopt.
std::vector<byte> encode_relative_position(const RelativePosition& position,
                                           std::pmr::memory_resource* memory =
                                               std::pmr::new_delete_resource());
std::optional<RelativePosition> decode_relative_position(
    std::span<const byte> bytes,
    std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

// relativePositionToJSON / createRelativePositionFromJSON: the same fields with Yjs's names, `item`
// and `type` as {client, clock} objects.
std::string relative_position_to_json(const RelativePosition& position);
std::optional<RelativePosition> relative_position_from_json(
    std::string_view json, std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

}
