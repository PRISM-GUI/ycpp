// yjs/src/utils/DeleteSet.js
#include "ycpp/delete_set.hpp"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <limits>
#include <utility>

namespace ycpp {

namespace {

std::uint64_t range_end(const DeleteRange& range) {
  return static_cast<std::uint64_t>(range.clock) + range.len;
}

// sortAndMergeDeleteSet merges when the left range ends at or after the right one starts, so
// touching ranges become a single range.
bool mergeable(const DeleteRange& left, std::uint32_t clock) {
  return range_end(left) >= clock;
}

// One range into an already sorted and merged list: O(log n) search plus the shift.
void insert_range(std::pmr::vector<DeleteRange>& ranges, const DeleteRange& range) {
  const std::uint64_t end = range_end(range);
  const auto first = std::lower_bound(ranges.begin(), ranges.end(), range.clock,
                                      [](const DeleteRange& entry, std::uint32_t clock) {
                                        return !mergeable(entry, clock);
                                      });
  if (first == ranges.end() || first->clock > end) {
    ranges.insert(first, range);
    return;
  }
  std::uint64_t start = first->clock;
  if (range.clock < start) {
    start = range.clock;
  }
  std::uint64_t merged_end = range_end(*first);
  if (end > merged_end) {
    merged_end = end;
  }
  auto last = first + 1;
  while (last != ranges.end() && last->clock <= merged_end) {
    if (range_end(*last) > merged_end) {
      merged_end = range_end(*last);
    }
    ++last;
  }
  *first = DeleteRange{static_cast<std::uint32_t>(start),
                       static_cast<std::uint32_t>(merged_end - start)};
  ranges.erase(first + 1, last);
}

// A whole list at once: sort, then merge in one pass. Decoding uses this because Yjs writes
// clients in descending order, which makes one sorted insert per entry quadratic.
void merge_ranges(std::pmr::vector<DeleteRange>& ranges) {
  std::sort(ranges.begin(), ranges.end(),
            [](const DeleteRange& lhs, const DeleteRange& rhs) { return lhs.clock < rhs.clock; });
  std::size_t write = 0;
  for (std::size_t read = 0; read < ranges.size(); ++read) {
    const DeleteRange range = ranges[read];
    if (range.len == 0) {
      continue;
    }
    if (write > 0 && mergeable(ranges[write - 1], range.clock)) {
      const DeleteRange& last = ranges[write - 1];
      const std::uint64_t end = std::max(range_end(last), range_end(range));
      ranges[write - 1].len = static_cast<std::uint32_t>(end - last.clock);
      continue;
    }
    ranges[write++] = range;
  }
  ranges.resize(write);
}

}

bool DeleteSet::client_before(const DeleteClient& entry, std::uint64_t client) {
  return entry.client < client;
}

DeleteSet::DeleteSet(std::pmr::memory_resource* memory) : clients_(memory), client_order_(memory) {}

void DeleteSet::add(std::uint64_t client, std::uint32_t clock, std::uint32_t len) {
  if (len == 0) {
    return;
  }
  if (static_cast<std::uint64_t>(clock) + len > std::numeric_limits<std::uint32_t>::max()) {
    assert(false && "delete range clock + len must fit in the uint32 clock space");
    return;
  }
  insert_range(ranges_for(client), DeleteRange{clock, len});
}

bool DeleteSet::contains(ID id) const {
  const auto position = std::lower_bound(clients_.begin(), clients_.end(), id.client, client_before);
  if (position == clients_.end() || position->client != id.client) {
    return false;
  }
  const auto& ranges = position->ranges;
  const auto found =
      std::upper_bound(ranges.begin(), ranges.end(), id.clock,
                       [](std::uint32_t clock, const DeleteRange& range) { return clock < range.clock; });
  if (found == ranges.begin()) {
    return false;
  }
  return static_cast<std::uint64_t>(id.clock) < range_end(*(found - 1));
}

void DeleteSet::merge(const DeleteSet& other) {
  if (&other == this) {
    return;
  }
  for (const DeleteClient& entry : other.clients_) {
    clients_.push_back(DeleteClient{
        entry.client,
        std::pmr::vector<DeleteRange>(entry.ranges.begin(), entry.ranges.end(),
                                      clients_.get_allocator().resource())});
  }
  // Append the whole order and let canonicalize sort it once; matching it client by client would
  // be quadratic in the number of clients.
  client_order_.insert(client_order_.end(), other.client_order_.begin(), other.client_order_.end());
  canonicalize();
}

void DeleteSet::canonicalize() {
  std::sort(clients_.begin(), clients_.end(),
            [](const DeleteClient& lhs, const DeleteClient& rhs) { return lhs.client < rhs.client; });
  // Repeated entries for one client are joined before any of them is merged: merging as each repeat
  // arrives would re-sort the whole growing group, and an untrusted update can repeat a client as
  // often as it likes.
  std::size_t write = 0;
  for (std::size_t read = 0; read < clients_.size(); ++read) {
    if (write > 0 && clients_[write - 1].client == clients_[read].client) {
      auto& target = clients_[write - 1].ranges;
      target.insert(target.end(), clients_[read].ranges.begin(), clients_[read].ranges.end());
      continue;
    }
    if (write != read) {
      clients_[write] = std::move(clients_[read]);
    }
    ++write;
  }
  clients_.resize(write);
  std::size_t kept = 0;
  for (std::size_t read = 0; read < clients_.size(); ++read) {
    merge_ranges(clients_[read].ranges);
    if (clients_[read].ranges.empty()) {
      continue;
    }
    if (kept != read) {
      clients_[kept] = std::move(clients_[read]);
    }
    ++kept;
  }
  clients_.resize(kept);
  canonicalize_order();
}

// Each client keeps the place of its first appearance, and a client whose ranges all merged away
// leaves the set. Sorting (client, first index) pairs and then walking them beside the sorted
// clients replaces a search per entry: an update may name the same client a hundred thousand
// times, and a lookup per name is quadratic.
void DeleteSet::canonicalize_order() {
  std::pmr::memory_resource* memory = clients_.get_allocator().resource();
  std::pmr::vector<std::pair<std::uint64_t, std::size_t>> order(memory);
  order.reserve(client_order_.size());
  for (std::size_t index = 0; index < client_order_.size(); ++index) {
    order.emplace_back(client_order_[index], index);
  }
  std::sort(order.begin(), order.end());
  std::pmr::vector<std::pair<std::size_t, std::uint64_t>> kept(memory);
  kept.reserve(order.size());
  std::pmr::vector<std::uint64_t> unmatched(memory);
  std::size_t cursor = 0;
  for (std::size_t read = 0; read < order.size(); ++read) {
    if (read != 0 && order[read].first == order[read - 1].first) {
      continue;
    }
    while (cursor < clients_.size() && clients_[cursor].client < order[read].first) {
      // A client added straight into the ranges still has to be walkable, or its ranges are never
      // read.
      unmatched.push_back(clients_[cursor].client);
      ++cursor;
    }
    if (cursor < clients_.size() && clients_[cursor].client == order[read].first) {
      kept.emplace_back(order[read].second, order[read].first);
      ++cursor;
    }
  }
  for (; cursor < clients_.size(); ++cursor) {
    unmatched.push_back(clients_[cursor].client);
  }
  std::sort(kept.begin(), kept.end());
  client_order_.clear();
  client_order_.reserve(kept.size() + unmatched.size());
  for (const auto& entry : kept) {
    client_order_.push_back(entry.second);
  }
  client_order_.insert(client_order_.end(), unmatched.begin(), unmatched.end());
}

std::size_t DeleteSet::range_count() const {
  std::size_t total = 0;
  for (const DeleteClient& entry : clients_) {
    total += entry.ranges.size();
  }
  return total;
}

void DeleteSet::clear() {
  clients_.clear();
  client_order_.clear();
}

std::span<const DeleteRange> DeleteSet::ranges(std::uint64_t client) const {
  const auto position = std::lower_bound(clients_.begin(), clients_.end(), client, client_before);
  if (position == clients_.end() || position->client != client) {
    return {};
  }
  return position->ranges;
}

std::pmr::vector<DeleteRange>& DeleteSet::ranges_for(std::uint64_t client) {
  const auto position = std::lower_bound(clients_.begin(), clients_.end(), client, client_before);
  if (position != clients_.end() && position->client == client) {
    return position->ranges;
  }
  const auto inserted = clients_.insert(
      position,
      DeleteClient{client, std::pmr::vector<DeleteRange>(clients_.get_allocator().resource())});
  client_order_.push_back(client);
  return inserted->ranges;
}

std::pmr::vector<DeleteRange>& DeleteSet::append_client(std::uint64_t client) {
  clients_.push_back(
      DeleteClient{client, std::pmr::vector<DeleteRange>(clients_.get_allocator().resource())});
  client_order_.push_back(client);
  return clients_.back().ranges;
}

void DeleteSet::encode(Encoder& encoder) const {
  encoder.write_var_uint(clients_.size());
  for (std::size_t index = clients_.size(); index > 0; --index) {
    const DeleteClient& entry = clients_[index - 1];
    encoder.write_var_uint(entry.client);
    encoder.write_var_uint(entry.ranges.size());
    for (const DeleteRange& range : entry.ranges) {
      encoder.write_var_uint(range.clock);
      encoder.write_var_uint(range.len);
    }
  }
}

std::expected<DeleteSet, Error> DeleteSet::decode(Decoder& decoder) {
  const auto clients = decoder.read_var_uint();
  if (!clients) {
    return std::unexpected(clients.error());
  }
  constexpr std::uint64_t max_clock = std::numeric_limits<std::uint32_t>::max();
  DeleteSet set(decoder.memory());
  for (std::uint64_t index = 0; index < *clients; ++index) {
    const auto client = decoder.read_var_uint();
    if (!client) {
      return std::unexpected(client.error());
    }
    const auto count = decoder.read_var_uint();
    if (!count) {
      return std::unexpected(count.error());
    }
    std::pmr::vector<DeleteRange>& ranges = set.append_client(*client);
    for (std::uint64_t item = 0; item < *count; ++item) {
      const auto clock = decoder.read_var_uint();
      if (!clock) {
        return std::unexpected(clock.error());
      }
      const auto len = decoder.read_var_uint();
      if (!len) {
        return std::unexpected(len.error());
      }
      if (*clock + *len > max_clock) {
        return std::unexpected(Error::malformed);
      }
      ranges.push_back(
          DeleteRange{static_cast<std::uint32_t>(*clock), static_cast<std::uint32_t>(*len)});
    }
  }
  set.canonicalize();
  return set;
}

}
