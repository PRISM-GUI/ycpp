#include "ycpp/array.hpp"

#include "ycpp/doc.hpp"
#include "ycpp/utf8.hpp"

namespace ycpp {

ArrayRef Doc::array(std::string_view root_name) {
  if (!utf8::is_valid(root_name)) {
    return ArrayRef{};
  }
  return ArrayRef{this, root_name};
}

ArrayRef::ArrayRef(Doc* doc, std::string_view name) : doc_(doc), name_(name) {}

bool ArrayRef::same_as(const ArrayRef& other) const {
  return doc_ == other.doc_ && name_ == other.name_;
}

std::size_t ArrayRef::length() const {
  return doc_ == nullptr ? 0 : doc_->sequence_length(std::nullopt, name_);
}

std::optional<Any> ArrayRef::get(std::size_t index) const {
  return doc_ == nullptr ? std::nullopt : doc_->sequence_get(std::nullopt, name_, index);
}

std::vector<Any> ArrayRef::slice(std::ptrdiff_t start, std::ptrdiff_t end) const {
  return doc_ == nullptr ? std::vector<Any>{}
                         : doc_->sequence_slice(std::nullopt, name_, start, end);
}

bool ArrayRef::insert(std::size_t index, std::span<const Any> values) {
  return doc_ != nullptr && doc_->sequence_insert(std::nullopt, name_, index, values);
}

bool ArrayRef::push_back(const Any& value) {
  return insert(length(), std::span<const Any>(&value, 1));
}

bool ArrayRef::push_front(const Any& value) {
  return insert(0, std::span<const Any>(&value, 1));
}

bool ArrayRef::erase(std::size_t index, std::size_t length) {
  return doc_ != nullptr && doc_->sequence_erase(std::nullopt, name_, index, length);
}

std::string ArrayRef::to_json() const {
  // Doc::to_json serialises a root as a map, so the array is written here from its elements.
  std::string out = "[";
  const std::size_t count = length();
  for (std::size_t index = 0; index < count; ++index) {
    if (index != 0) {
      out.push_back(',');
    }
    const std::optional<Any> value = get(index);
    out += value.has_value() ? ycpp::to_json(*value) : "null";
  }
  out.push_back(']');
  return out;
}

}  // namespace ycpp
