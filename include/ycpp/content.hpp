// yjs/src/structs/Content.js and Content{Any,Binary,Deleted,Doc,Embed,Format,JSON,String,Type}.js
#pragma once

#include <cstdint>
#include <memory_resource>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "ycpp/any.hpp"

namespace ycpp {

// Content refs, the same numbers as Content*.getRef().
enum class ContentKind : std::uint8_t {
  deleted = 1,
  json = 2,
  binary = 3,
  string = 4,
  embed = 5,
  format = 6,
  type = 7,
  any = 8,
  doc = 9,
};

// Type refs from ContentType.js. Only the element and hook refs are followed by a name.
inline constexpr std::uint32_t array_ref = 0;
inline constexpr std::uint32_t map_ref = 1;
inline constexpr std::uint32_t text_ref = 2;
inline constexpr std::uint32_t xml_element_ref = 3;
inline constexpr std::uint32_t xml_hook_ref = 5;

struct ContentDeleted {
  std::uint32_t len = 0;
};

// JSON payloads stay text: they round-trip byte for byte, and nothing parses them until a Text
// build needs the values.
struct ContentJson {
  std::pmr::vector<std::pmr::string> values;
};

struct ContentBinary {
  std::pmr::vector<byte> bytes;
};

struct ContentString {
  std::pmr::string text;
  std::uint32_t utf16_length = 0;
};

struct ContentEmbed {
  std::pmr::string json;
};

struct ContentFormat {
  std::pmr::string key;
  std::pmr::string json;
};

struct ContentType {
  std::uint32_t type_ref = 0;
  std::pmr::string node_name;
};

struct ContentAny {
  std::pmr::vector<Any> values;
};

struct ContentDoc {
  std::pmr::string guid;
  Any options;
};

using Content =
    std::variant<ContentDeleted, ContentJson, ContentBinary, ContentString, ContentEmbed, ContentFormat,
                 ContentType, ContentAny, ContentDoc>;

ContentKind content_kind(const Content& content);

// Clock units the content occupies: one per value, per character in UTF-16 units, or a stored len.
std::uint32_t content_length(const Content& content);

// The first `len` clock units of content, and everything from clock unit `from` on. Splitting an
// item needs both; strings are cut by UTF-16 unit on a code point boundary.
Content content_prefix(const Content& content, std::uint32_t len,
                       std::pmr::memory_resource* memory);
Content content_suffix(const Content& content, std::uint32_t from,
                       std::pmr::memory_resource* memory);

// The tail of a UTF-8 string after `units` UTF-16 code units.
std::string_view utf16_tail(std::string_view text, std::uint32_t units);

}
