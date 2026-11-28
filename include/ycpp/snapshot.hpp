// yjs/src/utils/Snapshot.js
#pragma once

#include <cstddef>
#include <expected>
#include <memory>
#include <memory_resource>
#include <span>
#include <vector>

#include "ycpp/delete_set.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/error.hpp"
#include "ycpp/state_vector.hpp"

namespace ycpp {

struct Item;

// A point in a document's history: what was deleted and how far each client had got. Yjs restores it
// with createDocFromSnapshot, and asks whether an update is already part of it.
struct Snapshot {
  Snapshot() = default;
  // Both halves keep their own buffers, so a snapshot made from a memory resource allocates from it.
  explicit Snapshot(std::pmr::memory_resource* memory) : ds(memory), sv(memory) {}
  Snapshot(DeleteSet deletions, StateVector state) : ds(std::move(deletions)), sv(std::move(state)) {}

  // The ranges deleted as of this snapshot.
  DeleteSet ds;
  // The clock each client had reached.
  StateVector sv;
};

// Yjs emptySnapshot: no deletions, no clients.
Snapshot empty_snapshot(std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

// Yjs equalSnapshots: same clients and clocks, and the same delete ranges in the same order. A
// delete set keeps its ranges sorted, so this is an equality, not a set comparison with merging.
bool equal_snapshots(const Snapshot& left, const Snapshot& right);

// writeDeleteSet + writeStateVector, in the v1 delete-set encoding and in the v2 one, which writes
// each clock as a delta from the previous range and each length one lower.
std::vector<byte> encode_snapshot(const Snapshot& snapshot,
                                  std::pmr::memory_resource* memory =
                                      std::pmr::new_delete_resource());
std::vector<byte> encode_snapshot_v2(const Snapshot& snapshot,
                                     std::pmr::memory_resource* memory =
                                         std::pmr::new_delete_resource());

// Untrusted input: a truncated or inconsistent snapshot is refused, and no buffer is reserved from a
// wire count.
std::expected<Snapshot, Error> decode_snapshot(
    std::span<const byte> bytes,
    std::pmr::memory_resource* memory = std::pmr::new_delete_resource());
std::expected<Snapshot, Error> decode_snapshot_v2(
    std::span<const byte> bytes,
    std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

// Yjs isVisible: whether an item was visible at the snapshot. A null snapshot means "now", where an
// item is visible exactly when it is not deleted.
bool is_visible(const Item& item, const Snapshot* snapshot);

// Yjs snapshotContainsUpdate: every struct in the update is already in the snapshot's state vector,
// and its delete set adds nothing the snapshot does not already have. The update is replayed into a
// throwaway document rather than walked again here.
// simplify: that costs a full parse; a header-only walk would be cheaper if this ever runs per
// incoming update.
bool snapshot_contains_update(const Snapshot& snapshot, std::span<const byte> update);
bool snapshot_contains_update_v2(const Snapshot& snapshot, std::span<const byte> update);

}
