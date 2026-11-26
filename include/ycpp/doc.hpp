// yjs/src/utils/Doc.js, with the apply path of yjs/src/utils/encoding.js applyUpdate
#pragma once

#include <cstdint>
#include <expected>
#include <memory_resource>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/encoding.hpp"
#include "ycpp/error.hpp"
#include "ycpp/state_vector.hpp"
#include "ycpp/store.hpp"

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
  explicit Doc(std::uint64_t client_id,
               std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  std::uint64_t client_id() const { return client_id_; }

  std::expected<void, Error> apply_update(std::span<const byte> update);

  StateVector state_vector() const;

  std::vector<byte> encode_state_as_update(const StateVector& state = StateVector{}) const;

  // Current values of a root map as JSON with sorted keys, matching Y.Map.toJSON(). Content this
  // build cannot read yet renders as an empty object.
  std::string to_json(std::string_view root) const;

  Connection on_update(UpdateHandler handler, void* context = nullptr);

private:
  struct Observer {
    std::uint64_t id = 0;
    UpdateHandler handler = nullptr;
    void* context = nullptr;
  };

  std::uint64_t client_id_;
  std::pmr::memory_resource* memory_;
  StructStore store_;
  std::pmr::vector<Observer> observers_;
  std::uint64_t last_observer_ = 0;
};

}
