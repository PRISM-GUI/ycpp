// yjs/src/structs/Content.js and Content{Any,Binary,Deleted,Doc,Embed,Format,JSON,String,Type}.js
#include "ycpp/content.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace ycpp {

namespace {

constexpr ContentKind kinds[] = {
    ContentKind::deleted, ContentKind::json,  ContentKind::binary, ContentKind::string,
    ContentKind::embed,   ContentKind::format, ContentKind::type,  ContentKind::any,
    ContentKind::doc,
};

}

ContentAny::ContentAny(std::pmr::vector<Any> values) {
  if (values.empty()) {
    return;
  }
  if (values.size() == 1) {
    values_.emplace<Any>(std::move(values.front()));
    return;
  }
  values_.emplace<std::pmr::vector<Any>>(std::move(values));
}

// A producer that already holds one value skips the one-element vector: no block, no move out of it.
ContentAny::ContentAny(const Any& value) : values_(std::in_place_type<Any>, value) {}

ContentAny::ContentAny(Any&& value) : values_(std::in_place_type<Any>, std::move(value)) {}

ContentAny::ContentAny(ContentAny&& other) noexcept {
  if (Any* single = std::get_if<Any>(&other.values_)) {
    values_.emplace<Any>(std::move(*single));
  } else if (std::pmr::vector<Any>* run = std::get_if<std::pmr::vector<Any>>(&other.values_)) {
    values_.emplace<std::pmr::vector<Any>>(std::move(*run));
  }
}

ContentAny& ContentAny::operator=(ContentAny&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  if (Any* single = std::get_if<Any>(&other.values_)) {
    if (Any* mine = std::get_if<Any>(&values_)) {
      *mine = std::move(*single);
    } else {
      values_.emplace<Any>(std::move(*single));
    }
  } else if (std::pmr::vector<Any>* run = std::get_if<std::pmr::vector<Any>>(&other.values_)) {
    if (std::pmr::vector<Any>* mine = std::get_if<std::pmr::vector<Any>>(&values_)) {
      *mine = std::move(*run);
    } else {
      values_.emplace<std::pmr::vector<Any>>(std::move(*run));
    }
  } else {
    values_.emplace<std::monostate>();
  }
  return *this;
}

std::size_t ContentAny::size() const {
  if (std::holds_alternative<std::monostate>(values_)) {
    return 0;
  }
  if (std::holds_alternative<Any>(values_)) {
    return 1;
  }
  return std::get<std::pmr::vector<Any>>(values_).size();
}

const Any& ContentAny::operator[](std::size_t index) const {
  if (const auto* values = std::get_if<std::pmr::vector<Any>>(&values_)) {
    return (*values)[index];
  }
  return std::get<Any>(values_);
}

std::size_t ContentAny::capacity() const {
  if (const auto* values = std::get_if<std::pmr::vector<Any>>(&values_)) {
    return values->capacity();
  }
  return size();
}

std::pmr::vector<Any> ContentAny::release(std::pmr::memory_resource* memory) {
  if (auto* values = std::get_if<std::pmr::vector<Any>>(&values_)) {
    return std::move(*values);
  }
  std::pmr::vector<Any> values(memory);
  if (auto* value = std::get_if<Any>(&values_)) {
    values.emplace_back(std::move(*value));
  }
  return values;
}

void ContentAny::reserve(std::size_t needed, std::pmr::memory_resource* memory) {
  if (needed <= size()) {
    return;
  }
  std::pmr::vector<Any> values = release(memory);
  values.reserve(needed);
  values_ = std::move(values);
}

// A run merges one element at a time, so an exact fit would reallocate and copy the whole run on
// every append (O(n^2) for n appends). Grow like a JS array instead: half again as much.
void ContentAny::append(ContentAny&& tail, std::pmr::memory_resource* memory) {
  std::pmr::vector<Any> incoming = tail.release(memory);
  if (incoming.empty()) {
    return;
  }
  if (empty()) {
    values_ = std::move(incoming);
    return;
  }
  std::pmr::vector<Any> merged = release(memory);
  const std::size_t needed = merged.size() + incoming.size();
  if (needed > merged.capacity()) {
    merged.reserve(std::max(needed, merged.capacity() + merged.capacity() / 2));
  }
  merged.insert(merged.end(), std::make_move_iterator(incoming.begin()),
                std::make_move_iterator(incoming.end()));
  values_ = std::move(merged);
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
    return static_cast<std::uint32_t>(any->size());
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
