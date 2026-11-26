// yjs/src/utils/DeleteSet.js
#include "ycpp/delete_set.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>

namespace ycpp {

namespace {

std::uint64_t range_end(const DeleteRange& range) {
  return static_cast<std::uint64_t>(range.clock) + range.len;
}

// Same rule as sortAndMergeDeleteSet: ranges merge when the left one ends at or after the right
// one starts, so touching ranges become a single range.
void insert_range(std::pmr::vector<DeleteRange>& ranges, const DeleteRange& range) {
  const std::uint64_t end = range_end(range);
  const auto first = std::lower_bound(
      ranges.begin(), ranges.end(), range.clock,
      [](const DeleteRange& entry, std::uint32_t clock) { return range_end(entry) < clock; });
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

}

bool DeleteSet::client_before(const ClientRanges& entry, std::uint64_t client) {
  return entry.client < client;
}

DeleteSet::DeleteSet(std::pmr::memory_resource* memory) : clients_(memory) {}

void DeleteSet::add(std::uint64_t client, std::uint32_t clock, std::uint32_t len) {
  if (len == 0) {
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
  for (const ClientRanges& entry : other.clients_) {
    for (const DeleteRange& range : entry.ranges) {
      add(entry.client, range.clock, range.len);
    }
  }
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
      ClientRanges{client, std::pmr::vector<DeleteRange>(clients_.get_allocator().resource())});
  return inserted->ranges;
}

void DeleteSet::encode(Encoder& encoder) const {
  encoder.write_var_uint(clients_.size());
  for (std::size_t index = clients_.size(); index > 0; --index) {
    const ClientRanges& entry = clients_[index - 1];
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
      set.add(*client, static_cast<std::uint32_t>(*clock), static_cast<std::uint32_t>(*len));
    }
  }
  return set;
}

}
