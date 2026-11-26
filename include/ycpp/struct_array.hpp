// yjs/src/utils/StructStore.js
// One client's structs, in clock order. A pmr::vector copies every struct at each growth, and both
// arrays are alive during the reallocation, so a 10k-struct document peaks at 1.7x its final size.
// A deque never copies, but its 512-byte blocks hold two structs each and scatter the array. Fixed
// chunks: nothing is copied, the slack is one chunk, and a chunk is contiguous.
#pragma once

#include <cstddef>
#include <memory>
#include <memory_resource>
#include <utility>

#include "ycpp/item.hpp"

namespace ycpp {

class StructArray {
public:
  static constexpr std::size_t chunk_size = 16;

  explicit StructArray(std::pmr::memory_resource* memory = std::pmr::new_delete_resource())
      : memory_(memory), chunks_(memory) {}

  StructArray(const StructArray& other) : memory_(other.memory_), chunks_(other.memory_) {
    for (std::size_t index = 0; index < other.size_; ++index) {
      push_back(other[index]);
    }
  }

  StructArray& operator=(const StructArray& other) {
    if (this != &other) {
      clear();
      for (std::size_t index = 0; index < other.size_; ++index) {
        push_back(other[index]);
      }
    }
    return *this;
  }

  StructArray(StructArray&& other) noexcept
      : memory_(other.memory_), chunks_(std::move(other.chunks_)), size_(other.size_) {
    other.size_ = 0;
  }

  StructArray& operator=(StructArray&& other) noexcept {
    if (this != &other) {
      clear();
      memory_ = other.memory_;
      chunks_ = std::move(other.chunks_);
      size_ = other.size_;
      other.size_ = 0;
    }
    return *this;
  }

  ~StructArray() { clear(); }

  std::size_t size() const { return size_; }
  bool empty() const { return size_ == 0; }

  Struct& operator[](std::size_t index) { return chunk(index)[index % chunk_size]; }
  const Struct& operator[](std::size_t index) const { return chunk(index)[index % chunk_size]; }

  Struct& front() { return (*this)[0]; }
  const Struct& front() const { return (*this)[0]; }
  Struct& back() { return (*this)[size_ - 1]; }
  const Struct& back() const { return (*this)[size_ - 1]; }

  void push_back(Struct value) { insert(size_, std::move(value)); }

  void insert(std::size_t position, Struct value) {
    ensure_chunk(size_);
    if (position == size_) {
      std::construct_at(&(*this)[size_], std::move(value));
      ++size_;
      return;
    }
    std::construct_at(&(*this)[size_], std::move((*this)[size_ - 1]));
    for (std::size_t index = size_ - 1; index > position; --index) {
      (*this)[index] = std::move((*this)[index - 1]);
    }
    (*this)[position] = std::move(value);
    ++size_;
  }

  void erase(std::size_t first, std::size_t last) {
    const std::size_t dropped = last - first;
    for (std::size_t index = first; index + dropped < size_; ++index) {
      (*this)[index] = std::move((*this)[index + dropped]);
    }
    for (std::size_t index = size_ - dropped; index < size_; ++index) {
      std::destroy_at(&(*this)[index]);
    }
    size_ -= dropped;
    release_empty_chunks();
  }


  void clear() noexcept {
    for (std::size_t index = 0; index < size_; ++index) {
      std::destroy_at(&(*this)[index]);
    }
    for (Struct* block : chunks_) {
      memory_->deallocate(block, chunk_size * sizeof(Struct), alignof(Struct));
    }
    chunks_.clear();
    size_ = 0;
  }

  // Chunked storage still gives the array a random access iterator, so callers can use the standard
  // algorithms and range-for on it.
  template <bool constant>
  class basic_iterator {
  public:
    using iterator_category = std::random_access_iterator_tag;
    using iterator_concept = std::random_access_iterator_tag;
    using value_type = Struct;
    using difference_type = std::ptrdiff_t;
    using pointer = std::conditional_t<constant, const Struct*, Struct*>;
    using reference = std::conditional_t<constant, const Struct&, Struct&>;

    basic_iterator() = default;
    basic_iterator(std::conditional_t<constant, const StructArray*, StructArray*> array,
                   std::size_t index)
        : array_(array), index_(index) {}
    basic_iterator(const basic_iterator<false>& other)
      requires constant
        : array_(other.array_), index_(other.index_) {}

    reference operator*() const { return (*array_)[index_]; }
    pointer operator->() const { return &(*array_)[index_]; }
    reference operator[](difference_type offset) const { return (*array_)[index_ + offset]; }

    basic_iterator& operator++() {
      ++index_;
      return *this;
    }
    basic_iterator operator++(int) {
      basic_iterator copy = *this;
      ++index_;
      return copy;
    }
    basic_iterator& operator--() {
      --index_;
      return *this;
    }
    basic_iterator operator--(int) {
      basic_iterator copy = *this;
      --index_;
      return copy;
    }
    basic_iterator& operator+=(difference_type offset) {
      index_ += offset;
      return *this;
    }
    basic_iterator& operator-=(difference_type offset) {
      index_ -= offset;
      return *this;
    }
    friend basic_iterator operator+(basic_iterator value, difference_type offset) {
      return value += offset;
    }
    friend basic_iterator operator+(difference_type offset, basic_iterator value) {
      return value += offset;
    }
    friend basic_iterator operator-(basic_iterator value, difference_type offset) {
      return value -= offset;
    }
    friend difference_type operator-(const basic_iterator& lhs, const basic_iterator& rhs) {
      return static_cast<difference_type>(lhs.index_) - static_cast<difference_type>(rhs.index_);
    }
    friend bool operator==(const basic_iterator& lhs, const basic_iterator& rhs) {
      return lhs.index_ == rhs.index_;
    }
    friend auto operator<=>(const basic_iterator& lhs, const basic_iterator& rhs) {
      return lhs.index_ <=> rhs.index_;
    }

  private:
    template <bool>
    friend class basic_iterator;
    std::conditional_t<constant, const StructArray*, StructArray*> array_ = nullptr;
    std::size_t index_ = 0;
  };

  using iterator = basic_iterator<false>;
  using const_iterator = basic_iterator<true>;

  iterator begin() { return iterator(this, 0); }
  iterator end() { return iterator(this, size_); }
  const_iterator begin() const { return const_iterator(this, 0); }
  const_iterator end() const { return const_iterator(this, size_); }

private:
  Struct* chunk(std::size_t index) const { return chunks_[index / chunk_size]; }

  void ensure_chunk(std::size_t index) {
    if (index / chunk_size < chunks_.size()) {
      return;
    }
    Struct* block = static_cast<Struct*>(
        memory_->allocate(chunk_size * sizeof(Struct), alignof(Struct)));
    chunks_.push_back(block);
  }

  void release_empty_chunks() {
    const std::size_t needed = (size_ + chunk_size - 1) / chunk_size;
    while (chunks_.size() > needed) {
      memory_->deallocate(chunks_.back(), chunk_size * sizeof(Struct), alignof(Struct));
      chunks_.pop_back();
    }
  }

  std::pmr::memory_resource* memory_;
  std::pmr::vector<Struct*> chunks_;
  std::size_t size_ = 0;
};

}
