// yjs/src/structs/Content.js and Content{Any,Binary,Deleted,Doc,Embed,Format,JSON,String,Type}.js
#pragma once

#include <cstdint>
#include <expected>
#include <memory_resource>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/error.hpp"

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

// Yjs counts string lengths in UTF-16 code units, so an emoji counts two. Malformed UTF-8 is
// rejected: a genuine peer writes strings through TextEncoder, which only emits valid UTF-8.
std::expected<std::uint32_t, Error> utf16_length(std::string_view text);

}
