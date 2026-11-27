// yjs/src/utils/DeleteSet.js
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory_resource>
#include <span>
#include <vector>

#include "ycpp/encoding.hpp"
#include "ycpp/error.hpp"
#include "ycpp/id.hpp"

namespace ycpp {

// A clock interval [clock, clock + len) that a client deleted. Yjs calls this DeleteItem.
struct DeleteRange {
  constexpr bool operator==(const DeleteRange&) const = default;

  std::uint32_t clock = 0;
  std::uint32_t len = 0;
};

// A client's merged delete ranges, as DeleteSet::clients() hands them out.
struct DeleteClient {
  std::uint64_t client = 0;
  std::pmr::vector<DeleteRange> ranges;
};

class DeleteSet {
public:
  explicit DeleteSet(std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  // Ranges are kept sorted and merged per client, which is what writeDeleteSet sends.
  void add(std::uint64_t client, std::uint32_t clock, std::uint32_t len);
  bool contains(ID id) const;
  bool empty() const { return clients_.empty(); }
  void merge(const DeleteSet& other);
  // Keeps the buffers: a transaction state is reused for the next write.
  void clear();

  std::size_t client_count() const { return clients_.size(); }
  std::size_t range_count() const;
  std::span<const DeleteClient> clients() const { return clients_; }
  std::span<const DeleteRange> ranges(std::uint64_t client) const;
  // The clients in the order they were first added. Yjs keeps its delete set in a Map and walks it in
  // that order, which the rich-text cleanup is sensitive to; `clients()` is sorted instead.
  std::span<const std::uint64_t> client_order() const { return client_order_; }

  void encode(Encoder& encoder) const;
  static std::expected<DeleteSet, Error> decode(Decoder& decoder);

  // The bulk path: a range is pushed straight into its client's list, and `canonicalize` sorts and
  // merges once at the end. `add` keeps the set ordered after every call, which costs a move per
  // range already there and turns loading N ranges into O(N^2).
  std::pmr::vector<DeleteRange>& append_client(std::uint64_t client);
  void canonicalize();

private:
  static bool client_before(const DeleteClient& entry, std::uint64_t client);
  std::pmr::vector<DeleteRange>& ranges_for(std::uint64_t client);
  // `client_order_` keeps each client once, in the order it was first added.
  void canonicalize_order();

  std::pmr::vector<DeleteClient> clients_;
  std::pmr::vector<std::uint64_t> client_order_;
};

}
