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

// JSON payloads are parsed at the boundary, as Yjs's readContent* do: the raw text of a peer is
// never kept, only the values it describes.
struct ContentJson {
  std::pmr::vector<Any> values;
};

struct ContentBinary {
  std::pmr::vector<byte> bytes;
};

struct ContentString {
  std::pmr::string text;
  std::uint32_t utf16_length = 0;
};

struct ContentEmbed {
  Any embed;
};

struct ContentFormat {
  std::pmr::string key;
  Any value;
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

// A payload that is rare in practice but would set the size of the whole variant otherwise. One
// element when present; a copy (a split) copies the payload, a move steals the allocation.
template <class T>
class Boxed {
public:
  Boxed() = default;
  explicit Boxed(std::pmr::memory_resource* memory) : held_(memory) {}
  Boxed(T value, std::pmr::memory_resource* memory)
      : held_(std::pmr::vector<T>(1, std::move(value), memory)) {}
  Boxed(const Boxed&) = default;
  Boxed(Boxed&&) noexcept = default;
  Boxed& operator=(const Boxed&) = default;
  Boxed& operator=(Boxed&&) noexcept = default;
  ~Boxed() = default;

  T& operator*() { return held_.front(); }
  const T& operator*() const { return held_.front(); }
  T* operator->() { return &held_.front(); }
  const T* operator->() const { return &held_.front(); }
  bool has_value() const { return !held_.empty(); }

private:
  std::pmr::vector<T> held_;
};

using Content =
    std::variant<ContentDeleted, ContentJson, ContentBinary, ContentString, ContentEmbed,
                 Boxed<ContentFormat>, ContentType, ContentAny, Boxed<ContentDoc>>;

ContentKind content_kind(const Content& content);

// The payload behind a boxed content kind, or nullptr when the content is another kind.
const ContentFormat* as_format(const Content& content);
const ContentDoc* as_doc(const Content& content);

// Clock units the content occupies: one per value, per character in UTF-16 units, or a stored len.
std::uint32_t content_length(const Content& content);

// Whether a list counts this content towards its length: Yjs ContentX.isCountable, false for a type,
// a format and a deleted range.
bool content_countable(const Content& content);

// The first `len` clock units of content, and everything from clock unit `from` on. Splitting an
// item needs both; strings are cut by UTF-16 unit on a code point boundary.
Content content_prefix(const Content& content, std::uint32_t len,
                       std::pmr::memory_resource* memory);
Content content_suffix(const Content& content, std::uint32_t from,
                       std::pmr::memory_resource* memory);

// The tail of a UTF-8 string after `units` UTF-16 code units.
std::string utf16_tail(std::string_view text, std::uint32_t units);

}
