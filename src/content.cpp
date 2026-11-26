// yjs/src/structs/Content.js and Content{Any,Binary,Deleted,Doc,Embed,Format,JSON,String,Type}.js
#include "ycpp/content.hpp"

namespace ycpp {

namespace {

constexpr ContentKind kinds[] = {
    ContentKind::deleted, ContentKind::json,  ContentKind::binary, ContentKind::string,
    ContentKind::embed,   ContentKind::format, ContentKind::type,  ContentKind::any,
    ContentKind::doc,
};

std::uint32_t minimum_code_point(std::size_t width) {
  if (width == 2) {
    return 0x80;
  }
  if (width == 3) {
    return 0x800;
  }
  if (width == 4) {
    return 0x10000;
  }
  return 0;
}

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

std::expected<std::uint32_t, Error> utf16_length(std::string_view text) {
  std::uint32_t units = 0;
  std::size_t index = 0;
  while (index < text.size()) {
    const auto lead = static_cast<unsigned char>(text[index]);
    std::size_t width = 0;
    std::uint32_t code_point = 0;
    if (lead < 0x80) {
      width = 1;
      code_point = lead;
    } else if ((lead & 0xe0) == 0xc0) {
      width = 2;
      code_point = lead & 0x1f;
    } else if ((lead & 0xf0) == 0xe0) {
      width = 3;
      code_point = lead & 0x0f;
    } else if ((lead & 0xf8) == 0xf0) {
      width = 4;
      code_point = lead & 0x07;
    } else {
      return std::unexpected(Error::malformed);
    }
    if (index + width > text.size()) {
      return std::unexpected(Error::malformed);
    }
    for (std::size_t offset = 1; offset < width; ++offset) {
      const auto continuation = static_cast<unsigned char>(text[index + offset]);
      if ((continuation & 0xc0) != 0x80) {
        return std::unexpected(Error::malformed);
      }
      code_point = (code_point << 6) | (continuation & 0x3f);
    }
    const bool surrogate = code_point >= 0xd800 && code_point <= 0xdfff;
    if (code_point < minimum_code_point(width) || code_point > 0x10ffff || surrogate) {
      return std::unexpected(Error::malformed);
    }
    units += code_point > 0xffff ? 2 : 1;
    index += width;
  }
  return units;
}

}
