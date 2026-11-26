// yjs/src/utils/Doc.js, with the apply path of yjs/src/utils/encoding.js applyUpdate
#pragma once

#include <cstdint>
#include <expected>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ycpp/encoding.hpp"
#include "ycpp/error.hpp"
#include "ycpp/state_vector.hpp"
#include "ycpp/store.hpp"
#include "ycpp/update.hpp"

namespace ycpp {

class Doc;

// Handle to an update observer. disconnecting is idempotent, and a Connection that outlives its Doc
// is inert.
class Connection {
public:
  Connection() = default;

  void disconnect();
  bool connected() const { return doc_ != nullptr; }

private:
  friend class Doc;
  Connection(Doc* doc, std::uint64_t id) : doc_(doc), id_(id) {}

  Doc* doc_ = nullptr;
  std::uint64_t id_ = 0;
};

// Called once per transaction that changed the document, with that transaction's v1 update.
using UpdateHandler = void (*)(void* context, std::span<const byte> update);

class Doc {
public:
  // `gc` mirrors Yjs doc.gc: deleted content is thrown away on transaction cleanup, and deleted
  // items whose own parent was thrown away become GC structs.
  explicit Doc(std::uint64_t client_id, bool gc = true,
               std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  std::uint64_t client_id() const { return client_id_; }
  bool gc() const { return gc_; }

  std::expected<void, Error> apply_update(std::span<const byte> update);

  StateVector state_vector() const;

  std::vector<byte> encode_state_as_update(const StateVector& state = StateVector{}) const;

  // Current values of a root map as JSON with sorted keys, matching Y.Map.toJSON(). Content this
  // build cannot read yet renders as an empty object.
  std::string to_json(std::string_view root) const;

  Connection on_update(UpdateHandler handler, void* context = nullptr);

private:
  // An item list: a root type, or the children of a type item. A map keeps one entry per key
  // pointing at the last item written for that key.
  struct Container {
    std::optional<ID> parent;
    std::pmr::string name;
    std::optional<ID> start;
    std::pmr::vector<std::pair<std::pmr::string, ID>> keys;
  };

  struct Observer {
    std::uint64_t id = 0;
    UpdateHandler handler = nullptr;
    void* context = nullptr;
  };

  // What take_struct did with one incoming struct.
  enum class Take { integrated, known, pending };

  // A delete range that arrived before the structs it covers.
  struct PendingDelete {
    std::uint64_t client = 0;
    std::uint32_t clock = 0;
    std::uint32_t len = 0;
  };

  friend class Connection;

  Container& container_root(std::string_view name);
  Container& container_item(ID parent);
  Container* find_container(std::optional<ID> parent, std::string_view name);
  const Container* find_root(std::string_view name) const;
  void set_key(Container& box, std::string_view key, ID id);
  std::optional<ID> key_head(const Container& box, std::string_view key) const;

  std::optional<std::uint64_t> missing_client(const Item& item) const;
  std::optional<ID> split_at(ID id);
  std::optional<ID> clean_end(ID id);
  void integrate(Item item);
  void integrate_gc(Item item);
  bool delete_range(ID id, std::uint32_t len);
  void delete_children(ID parent);
  void collect_children(ID parent, std::pmr::vector<ID>& ids);
  void collect_garbage(const DeleteSet& deletes);
  void gc_item(ID id, bool parent_gc);
  void gc_children(ID parent);
  void merge_structs(const DeleteSet& deletes, const StateVector& before);
  std::size_t merge_with_lefts(StructStore::ClientStructs& block, std::size_t position);
  bool merge_pair(Struct& left, Struct& right);
  bool merge_content(Content& left, const Content& right);
  Take take_struct(const Struct& value);
  bool apply_pending();
  bool apply_pending_structs();
  bool apply_pending_deletes();
  void notify(std::span<const byte> update);
  void remove_observer(std::uint64_t id);

  std::uint64_t client_id_;
  bool gc_;
  std::pmr::memory_resource* memory_;
  StructStore store_;
  std::pmr::vector<Container> containers_;
  std::pmr::vector<DecodedUpdate> pending_;
  std::pmr::vector<PendingDelete> pending_deletes_;
  // Delete ranges this transaction marked, the equivalent of Yjs transaction.deleteSet: cleanup
  // collects garbage and merges structs only inside them.
  DeleteSet applied_deletes_;
  std::pmr::vector<Observer> observers_;
  std::uint64_t last_observer_ = 0;
};

}
