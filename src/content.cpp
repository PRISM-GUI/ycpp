// yjs/src/structs/Content.js and Content{Any,Binary,Deleted,Doc,Embed,Format,JSON,String,Type}.js
#include "ycpp/content.hpp"

namespace ycpp {

namespace {

constexpr ContentKind kinds[] = {
    ContentKind::deleted, ContentKind::json,  ContentKind::binary, ContentKind::string,
    ContentKind::embed,   ContentKind::format, ContentKind::type,  ContentKind::any,
    ContentKind::doc,
};

}

ContentKind content_kind(const Content& content) {
  return kinds[content.index()];
}

std::uint32_t content_length(const Content& content) {
  if (const auto* deleted = std::get_if<ContentDeleted>(&content)) {
    return deleted->len;
  }
  if (const auto* json = std::get_if<ContentJson>(&content)) {
    return static_cast<std::uint32_t>(json->values.size());
  }
  if (const auto* text = std::get_if<ContentString>(&content)) {
    return text->utf16_length;
  }
  if (const auto* any = std::get_if<ContentAny>(&content)) {
    return static_cast<std::uint32_t>(any->values.size());
  }
  return 1;
}

std::uint32_t utf16_length(std::string_view text) {
  std::uint32_t units = 0;
  std::size_t index = 0;
  while (index < text.size()) {
    const auto lead = static_cast<unsigned char>(text[index]);
    std::size_t width = 1;
    if ((lead & 0xe0) == 0xc0) {
      width = 2;
    } else if ((lead & 0xf0) == 0xe0) {
      width = 3;
    } else if (lead >= 0xf0) {
      width = 4;
    }
    index += width;
    units += width == 4 ? 2 : 1;
  }
  return units;
}

}
