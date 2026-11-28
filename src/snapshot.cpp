// yjs/src/utils/Snapshot.js
#include "ycpp/snapshot.hpp"

#include <memory_resource>
#include <span>
#include <vector>

#include "ycpp/doc.hpp"
#include "ycpp/item.hpp"

namespace ycpp {

// simplify: every function below is a stub returning a wrong value; the port itself lands with the
// implementation step.

}  // namespace

namespace ycpp {

Snapshot empty_snapshot(std::pmr::memory_resource* memory) {
  (void)memory;
  return Snapshot{};
}

bool equal_snapshots(const Snapshot& left, const Snapshot& right) {
  (void)left;
  (void)right;
  return false;
}

std::vector<byte> encode_snapshot(const Snapshot& snapshot, std::pmr::memory_resource* memory) {
  (void)snapshot;
  (void)memory;
  return {};
}

std::vector<byte> encode_snapshot_v2(const Snapshot& snapshot, std::pmr::memory_resource* memory) {
  (void)snapshot;
  (void)memory;
  return {};
}

std::expected<Snapshot, Error> decode_snapshot(std::span<const byte> bytes,
                                               std::pmr::memory_resource* memory) {
  (void)bytes;
  (void)memory;
  return std::unexpected(Error::unsupported);
}

std::expected<Snapshot, Error> decode_snapshot_v2(std::span<const byte> bytes,
                                                  std::pmr::memory_resource* memory) {
  (void)bytes;
  (void)memory;
  return std::unexpected(Error::unsupported);
}

bool is_visible(const Item& item, const Snapshot* snapshot) {
  (void)item;
  (void)snapshot;
  return false;
}

bool snapshot_contains_update(const Snapshot& snapshot, std::span<const byte> update) {
  (void)snapshot;
  (void)update;
  return false;
}

bool snapshot_contains_update_v2(const Snapshot& snapshot, std::span<const byte> update) {
  (void)snapshot;
  (void)update;
  return false;
}

Snapshot Doc::snapshot() const {
  return Snapshot{};
}

std::expected<void, Error> create_doc_from_snapshot(const Doc& origin, const Snapshot& snapshot,
                                                    Doc& target) {
  (void)origin;
  (void)snapshot;
  (void)target;
  return std::unexpected(Error::unsupported);
}

}
