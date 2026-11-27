// How a vector the codebase grows one element at a time grows: half again as much instead of twice
// as much, which keeps a third of the slack a doubling vector leaves behind.
#pragma once

#include <memory_resource>
#include <vector>

namespace ycpp {

template <class T>
void reserve_one(std::pmr::vector<T>& items) {
  if (items.size() < items.capacity()) {
    return;
  }
  items.reserve(items.capacity() == 0 ? 4 : items.capacity() + items.capacity() / 2);
}

}
