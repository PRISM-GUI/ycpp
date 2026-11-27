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

bool content_countable(const Content& content) {
  switch (content_kind(content)) {
    // ContentType.isCountable is true and its length 1: a nested type is one visible element of the
    // list that holds it, which is what makes an array of maps readable.
    case ContentKind::format:
    case ContentKind::deleted:
      return false;
    default:
      return true;
  }
}

const ContentFormat* as_format(const Content& content) {
  const auto* boxed = std::get_if<Boxed<ContentFormat>>(&content);
  return boxed != nullptr && boxed->has_value() ? &**boxed : nullptr;
}

const ContentDoc* as_doc(const Content& content) {
  const auto* boxed = std::get_if<Boxed<ContentDoc>>(&content);
  return boxed != nullptr && boxed->has_value() ? &**boxed : nullptr;
}

}
