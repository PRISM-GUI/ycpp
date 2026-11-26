// yjs/src/utils/Doc.js, with the apply path of yjs/src/utils/encoding.js applyUpdate
#include "ycpp/doc.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "ycpp/content.hpp"
#include "ycpp/item.hpp"
#include "ycpp/update.hpp"

namespace ycpp {

namespace {

ID struct_id(const Struct& value) {
  return std::visit([](const auto& node) -> ID { return node.id; }, value);
}

bool is_deleted_struct(const Struct& value) {
  if (std::holds_alternative<Gc>(value)) {
    return true;
  }
  const auto* item = std::get_if<Item>(&value);
  return item != nullptr && item->deleted;
}

Item shifted_item(const Item& item, std::uint32_t offset, std::pmr::memory_resource* memory) {
  Item shifted = item;
  shifted.id.clock += offset;
  shifted.origin = ID{item.id.client, static_cast<std::uint32_t>(shifted.id.clock - 1)};
  shifted.content = content_suffix(item.content, offset, memory);
  shifted.left.reset();
  shifted.right.reset();
  return shifted;
}

// createDeleteSetFromStructStore: deleted structs of a client become merged ranges.
DeleteSet delete_set_from_store(const StructStore& store, std::pmr::memory_resource* memory) {
  DeleteSet set(memory);
  for (const StructStore::ClientStructs& block : store.clients) {
    std::optional<DeleteRange> run;
    for (const Struct& value : block.structs) {
      if (!is_deleted_struct(value)) {
        if (run) {
          set.add(block.client, run->clock, run->len);
          run.reset();
        }
        continue;
      }
      const ID id = struct_id(value);
      const std::uint32_t len = struct_length(value);
      if (run && std::uint64_t{run->clock} + run->len == id.clock) {
        run->len += len;
      } else {
        if (run) {
          set.add(block.client, run->clock, run->len);
        }
        run = DeleteRange{id.clock, len};
      }
    }
    if (run) {
      set.add(block.client, run->clock, run->len);
    }
  }
  return set;
}

std::string map_value_json(const Content& content) {
  switch (content_kind(content)) {
    case ContentKind::any: {
      const auto& values = std::get<ContentAny>(content).values;
      return values.empty() ? "null" : to_json(values.back());
    }
    case ContentKind::string:
      return to_json_string(std::get<ContentString>(content).text);
    case ContentKind::json: {
      const auto& values = std::get<ContentJson>(content).values;
      return values.empty() ? "null" : std::string(values.back());
    }
    case ContentKind::embed:
      return std::string(std::get<ContentEmbed>(content).json);
    case ContentKind::type:
      return "{}";
    case ContentKind::deleted:
    case ContentKind::binary:
    case ContentKind::format:
    case ContentKind::doc:
      return "null";
  }
  return "null";
}

}

void Connection::disconnect() {
  if (doc_ != nullptr) {
    doc_->remove_observer(id_);
    doc_ = nullptr;
  }
}

Doc::Doc(std::uint64_t client_id, bool gc, std::pmr::memory_resource* memory)
    : client_id_(client_id),
      gc_(gc),
      memory_(memory),
      store_(memory),
      containers_(memory),
      pending_(memory),
      pending_deletes_(memory),
      applied_deletes_(memory),
      observers_(memory) {}

void Doc::remove_observer(std::uint64_t id) {
  const auto found = std::find_if(observers_.begin(), observers_.end(),
                                  [id](const Observer& observer) { return observer.id == id; });
  if (found != observers_.end()) {
    observers_.erase(found);
  }
}

void Doc::notify(std::span<const byte> update) {
  for (const Observer& observer : observers_) {
    if (observer.handler != nullptr) {
      observer.handler(observer.context, update);
    }
  }
}

Connection Doc::on_update(UpdateHandler handler, void* context) {
  observers_.push_back(Observer{++last_observer_, handler, context});
  return Connection{this, last_observer_};
}

std::expected<void, Error> Doc::apply_update(std::span<const byte> update) {
  auto decoded = decode_update(update, memory_);
  if (!decoded) {
    return std::unexpected(decoded.error());
  }
  StateVector before(memory_);
  for (const StructStore::ClientStructs& block : store_.clients) {
    before.set(block.client, store_.state_of(block.client));
  }
  applied_deletes_ = DeleteSet(memory_);
  bool changed = false;
  bool queued = false;
  for (const StructStore::ClientStructs& block : decoded->store.clients) {
    for (const Struct& value : block.structs) {
      switch (take_struct(value)) {
        case Take::integrated:
          changed = true;
          break;
        case Take::known:
          break;
        case Take::pending:
          queued = true;
          break;
      }
    }
  }
  for (const DeleteClient& entry : decoded->deletes.clients()) {
    const std::uint32_t state = store_.state_of(entry.client);
    for (const DeleteRange& range : entry.ranges) {
      const std::uint64_t end = std::uint64_t{range.clock} + range.len;
      if (range.clock >= state) {
        pending_deletes_.push_back(PendingDelete{entry.client, range.clock, range.len});
        continue;
      }
      const auto known_end = static_cast<std::uint32_t>(std::min<std::uint64_t>(end, state));
      if (delete_range(ID{entry.client, range.clock}, known_end - range.clock)) {
        changed = true;
      }
      if (end > state) {
        pending_deletes_.push_back(PendingDelete{entry.client, known_end,
                                                 static_cast<std::uint32_t>(end - known_end)});
      }
    }
  }
  if (queued) {
    pending_.push_back(std::move(*decoded));
  }
  if (apply_pending()) {
    changed = true;
  }
  if (changed) {
    // Transaction cleanup, in Yjs's order: throw deleted content away, then merge structs.
    if (gc_) {
      collect_garbage(applied_deletes_);
    }
    merge_structs(applied_deletes_, before);
    notify(update);
  }
  return {};
}

Doc::Take Doc::take_struct(const Struct& value) {
  const ID id = struct_id(value);
  const std::uint32_t length = struct_length(value);
  const std::uint32_t state = store_.state_of(id.client);
  const std::uint64_t end = std::uint64_t{id.clock} + length;
  if (end <= state) {
    return Take::known;
  }
  if (id.clock > state) {
    return Take::pending;
  }
  const auto offset = static_cast<std::uint32_t>(state - id.clock);
  const auto* item = std::get_if<Item>(&value);
  if (offset == 0) {
    if (item == nullptr) {
      store_.insert(value);
      return Take::integrated;
    }
    if (missing_client(*item)) {
      return Take::pending;
    }
    integrate(*item);
    return Take::integrated;
  }
  if (item != nullptr) {
    Item shifted = shifted_item(*item, offset, memory_);
    if (missing_client(shifted)) {
      return Take::pending;
    }
    integrate(std::move(shifted));
    return Take::integrated;
  }
  if (const auto* gc = std::get_if<Gc>(&value)) {
    store_.insert(Gc{ID{id.client, state}, gc->len - offset});
    return Take::integrated;
  }
  const auto* skip = std::get_if<Skip>(&value);
  store_.insert(Skip{ID{id.client, state}, skip->len - offset});
  return Take::integrated;
}

bool Doc::apply_pending() {
  bool changed = false;
  bool progress = true;
  while (progress) {
    progress = apply_pending_structs();
    progress = apply_pending_deletes() || progress;
    changed = changed || progress;
  }
  return changed;
}

bool Doc::apply_pending_structs() {
  bool integrated = false;
  std::size_t write = 0;
  for (std::size_t read = 0; read < pending_.size(); ++read) {
    DecodedUpdate& update = pending_[read];
    bool still_pending = false;
    for (StructStore::ClientStructs& block : update.store.clients) {
      std::size_t keep = 0;
      for (std::size_t index = 0; index < block.structs.size(); ++index) {
        switch (take_struct(block.structs[index])) {
          case Take::integrated:
            integrated = true;
            break;
          case Take::known:
            break;
          case Take::pending:
            // A self move-assignment empties a pmr vector, so only shift when a slot was freed.
            if (keep != index) {
              block.structs[keep] = std::move(block.structs[index]);
            }
            ++keep;
            still_pending = true;
            break;
        }
      }
      block.structs.resize(keep);
    }
    std::size_t blocks = 0;
    for (std::size_t index = 0; index < update.store.clients.size(); ++index) {
      if (update.store.clients[index].structs.empty()) {
        continue;
      }
      if (blocks != index) {
        update.store.clients[blocks] = std::move(update.store.clients[index]);
      }
      ++blocks;
    }
    update.store.clients.resize(blocks);
    if (still_pending) {
      if (write != read) {
        pending_[write] = std::move(update);
      }
      ++write;
    }
  }
  pending_.resize(write);
  return integrated;
}

bool Doc::apply_pending_deletes() {
  bool progress = false;
  std::size_t write = 0;
  for (std::size_t read = 0; read < pending_deletes_.size(); ++read) {
    const PendingDelete entry = pending_deletes_[read];
    const std::uint32_t state = store_.state_of(entry.client);
    if (entry.clock >= state) {
      pending_deletes_[write++] = entry;
      continue;
    }
    const std::uint64_t end = std::uint64_t{entry.clock} + entry.len;
    const auto known_end = static_cast<std::uint32_t>(std::min<std::uint64_t>(end, state));
    if (delete_range(ID{entry.client, entry.clock}, known_end - entry.clock)) {
      progress = true;
    }
    if (end > state) {
      pending_deletes_[write++] =
          PendingDelete{entry.client, known_end, static_cast<std::uint32_t>(end - known_end)};
    }
  }
  pending_deletes_.resize(write);
  return progress;
}

StateVector Doc::state_vector() const {
  StateVector vector(memory_);
  for (const StructStore::ClientStructs& block : store_.clients) {
    vector.set(block.client, store_.state_of(block.client));
  }
  return vector;
}

std::vector<byte> Doc::encode_state_as_update(const StateVector& state) const {
  Encoder encoder(memory_);
  write_state_as_update(encoder, store_, delete_set_from_store(store_, memory_), state);
  return {encoder.bytes().begin(), encoder.bytes().end()};
}

std::string Doc::to_json(std::string_view root) const {
  const Container* box = find_root(root);
  if (box == nullptr || box->keys.empty()) {
    return "{}";
  }
  std::vector<std::pair<std::string, std::string>> entries;
  for (const auto& [key, id] : box->keys) {
    const Item* item = store_.item_at(id);
    if (item == nullptr || item->deleted) {
      continue;
    }
    entries.emplace_back(std::string(key), map_value_json(item->content));
  }
  std::sort(entries.begin(), entries.end(),
            [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
  std::string json = "{";
  for (std::size_t index = 0; index < entries.size(); ++index) {
    if (index != 0) {
      json += ',';
    }
    json += to_json_string(entries[index].first);
    json += ':';
    json += entries[index].second;
  }
  json += '}';
  return json;
}

}
