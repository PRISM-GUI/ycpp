#pragma once

#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/encoding.hpp"

namespace ycpp {

class Doc;

// A cheap handle on a root array, like MapRef and TextRef. Every write goes through the document's
// own sequence helpers, so values are validated and each call is its own transaction.
class ArrayRef {
public:
  ArrayRef() = default;

  bool connected() const { return doc_ != nullptr; }
  bool same_as(const ArrayRef& other) const;

  std::size_t length() const;
  std::string to_json() const;

  std::optional<Any> get(std::size_t index) const;
  std::vector<Any> slice(std::ptrdiff_t start, std::ptrdiff_t end) const;

  // Out-of-range indices and unwritable values are rejected, leaving the array unchanged.
  bool insert(std::size_t index, std::span<const Any> values);
  bool push_back(const Any& value);
  bool push_front(const Any& value);
  bool erase(std::size_t index, std::size_t length);

private:
  friend class Doc;

  ArrayRef(Doc* doc, std::string_view name);
  Doc* doc_ = nullptr;
  std::string name_;
};

}  // namespace ycpp
