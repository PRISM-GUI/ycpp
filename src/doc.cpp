// yjs/src/utils/Doc.js, with the apply path of yjs/src/utils/encoding.js applyUpdate
#include "ycpp/doc.hpp"

#include "ycpp/text.hpp"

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

}

// The delete set of the whole store, derived at most once per change to the deleted clocks.
const DeleteSet& Doc::deletes() const {
  if (!deletes_valid_) {
    deletes_cache_ = delete_set_from_store(store_, memory_);
    deletes_valid_ = true;
  }
  return deletes_cache_;
}

void Doc::invalidate_deletes() const { deletes_valid_ = false; }

Doc::Doc(Doc&& other) noexcept
    : lifetime_(std::move(other.lifetime_)),
      client_id_(other.client_id_),
      gc_(other.gc_),
      memory_(other.memory_),
      store_(std::move(other.store_)),
      containers_(std::move(other.containers_)),
      keys_(std::move(other.keys_)),
      container_table_(std::move(other.container_table_)),
      pending_structs_(std::move(other.pending_structs_)),
      pending_missing_(std::move(other.pending_missing_)),
      deletes_cache_(std::move(other.deletes_cache_)),
      deletes_valid_(other.deletes_valid_),
      pending_deletes_(std::move(other.pending_deletes_)),
      transactions_(std::move(other.transactions_)),
      state_pool_(std::move(other.state_pool_)),
      dispatching_(other.dispatching_),
      local_depth_(other.local_depth_),
      pending_origin_(std::move(other.pending_origin_)),
      active_origin_(nullptr),
      no_origin_(),
      map_observers_(std::move(other.map_observers_)),
      text_observers_(std::move(other.text_observers_)),
      observers_(std::move(other.observers_)),
      last_observer_(other.last_observer_),
      marker_clock_(other.marker_clock_) {
  lifetime_->doc = this;
  // The moved-from document keeps a block of its own so its destructor has something to clear.
  other.lifetime_ = std::make_shared<DocLifetime>(DocLifetime{nullptr});
}

Doc& Doc::operator=(Doc&& other) noexcept {
  if (this != &other) {
    lifetime_->doc = nullptr;
    lifetime_ = std::move(other.lifetime_);
    client_id_ = other.client_id_;
    gc_ = other.gc_;
    memory_ = other.memory_;
    store_ = std::move(other.store_);
    containers_ = std::move(other.containers_);
    keys_ = std::move(other.keys_);
    container_table_ = std::move(other.container_table_);
    pending_structs_ = std::move(other.pending_structs_);
    pending_missing_ = std::move(other.pending_missing_);
    deletes_cache_ = std::move(other.deletes_cache_);
    deletes_valid_ = other.deletes_valid_;
    pending_deletes_ = std::move(other.pending_deletes_);
    transactions_ = std::move(other.transactions_);
    state_pool_ = std::move(other.state_pool_);
    dispatching_ = other.dispatching_;
    map_observers_ = std::move(other.map_observers_);
    text_observers_ = std::move(other.text_observers_);
    observers_ = std::move(other.observers_);
    last_observer_ = other.last_observer_;
    marker_clock_ = other.marker_clock_;
    lifetime_->doc = this;
    other.lifetime_ = std::make_shared<DocLifetime>(DocLifetime{nullptr});
  }
  return *this;
}

Doc::~Doc() {
  // Every handle that outlived the document sees this and stays inert.
  lifetime_->doc = nullptr;
}

bool Connection::connected() const {
  const std::shared_ptr<DocLifetime> lifetime = lifetime_.lock();
  return lifetime != nullptr && lifetime->doc != nullptr;
}

void Connection::disconnect() {
  if (const std::shared_ptr<DocLifetime> lifetime = lifetime_.lock()) {
    if (lifetime->doc != nullptr && id_ != 0) {
      lifetime->doc->remove_observer(id_);
    }
  }
  lifetime_.reset();
}

Doc::Doc(std::uint64_t client_id, bool gc, std::pmr::memory_resource* memory)
    : lifetime_(std::make_shared<DocLifetime>(DocLifetime{this})),
      client_id_(client_id),
      gc_(gc),
      memory_(memory),
      store_(memory),
      containers_(memory),
      keys_(memory),
      container_table_(memory),
      pending_structs_(memory),
      pending_missing_(memory),
      deletes_cache_(memory),
      pending_deletes_(memory),
      transactions_(memory),
      state_pool_(memory),
      map_observers_(memory),
      text_observers_(memory),
      observers_(memory) {}

void Doc::remove_observer(std::uint64_t id) {
  const auto found = std::find_if(observers_.begin(), observers_.end(),
                                  [id](const Observer& observer) { return observer.id == id; });
  if (found != observers_.end()) {
    observers_.erase(found);
  }
  const auto mapped = std::find_if(map_observers_.begin(), map_observers_.end(),
                                   [id](const MapObserverEntry& observer) {
                                     return observer.id == id;
                                   });
  if (mapped != map_observers_.end()) {
    map_observers_.erase(mapped);
  }
  const auto textual = std::find_if(text_observers_.begin(), text_observers_.end(),
                                    [id](const TextObserverEntry& observer) {
                                      return observer.id == id;
                                    });
  if (textual != text_observers_.end()) {
    text_observers_.erase(textual);
  }
}

bool Doc::observer_registered(std::uint64_t id) const {
  const auto found = std::find_if(observers_.begin(), observers_.end(),
                                  [id](const Observer& observer) { return observer.id == id; });
  if (found != observers_.end()) {
    return true;
  }
  const auto mapped = std::find_if(map_observers_.begin(), map_observers_.end(),
                                   [id](const MapObserverEntry& observer) {
                                     return observer.id == id;
                                   });
  return mapped != map_observers_.end();
}

void Doc::notify(std::span<const byte> update) {
  if (observers_.empty()) {
    return;
  }
  // Dispatch over a snapshot: a handler may add or remove listeners, and the vector must not move
  // under the loop. A listener removed before its turn is skipped, as Yjs's array copy does.
  const std::pmr::vector<Observer> snapshot(observers_.begin(), observers_.end(), memory_);
  // Holding the control block keeps it alive if a handler destroys the document, so the check below
  // is safe; without it the loop would keep calling into freed state.
  const std::shared_ptr<DocLifetime> lifetime = lifetime_;
  for (const Observer& observer : snapshot) {
    if (observer.handler != nullptr) {
      observer.handler(observer.context, update);
      if (lifetime->doc == nullptr) {
        return;
      }
    }
  }
}

Connection Doc::on_update(UpdateHandler handler, void* context) {
  observers_.push_back(Observer{++last_observer_, handler, context});
  return Connection{lifetime_, last_observer_};
}

namespace {

// What the streaming apply accumulates: the document, the structs that cannot land yet, and whether
// any struct was integrated.
struct StreamedApply {
  Doc* doc;
  std::pmr::vector<Struct> incoming;
  bool changed = false;
};

std::pmr::vector<Struct> merge_pending_runs(std::pmr::vector<Struct> older,
                                            std::pmr::vector<Struct> newer,
                                            std::pmr::memory_resource* memory);

}

std::expected<void, Error> Doc::apply_update(std::span<const byte> update) {
  begin_local(false);
  // A peer's structs invalidate the markers they land in front of, even when this apply runs
  // inside a user transaction (which would otherwise make the whole transaction look local).
  const bool was_applying = applying_remote_;
  applying_remote_ = true;
  StreamedApply streamed{this, std::pmr::vector<Struct>(memory_), false};
  auto deletes = stream_update(
      update, memory_,
      // The structs are integrated as they are read: a full state never sits in a second store.
      +[](void* raw, Struct& value, bool) {
        auto* state = static_cast<StreamedApply*>(raw);
        switch (state->doc->take_struct(value)) {
          case Take::integrated:
            state->changed = true;
            break;
          case Take::known:
            break;
          case Take::pending:
            // The struct still points into the update's key pool, which dies with it.
            state->doc->adopt_keys(value);
            state->incoming.push_back(std::move(value));
            break;
        }
      },
      &streamed);
  if (!deletes) {
    // stream_update validated the bytes before handing over any struct, so nothing was applied.
    applying_remote_ = was_applying;
    cancel_local();
    return std::unexpected(deletes.error());
  }
  bool changed = streamed.changed;
  // Yjs walks its delete set in the order the clients were added, and the rich-text cleanup depends
  // on that order, so the wire order is replayed rather than the sorted one.
  for (const std::uint64_t client : deletes->client_order()) {
    const std::uint32_t state = store_.state_of(client);
    for (const DeleteRange& range : deletes->ranges(client)) {
      const std::uint64_t end = std::uint64_t{range.clock} + range.len;
      if (range.clock >= state) {
        pending_deletes_.push_back(PendingDelete{client, range.clock, range.len});
        continue;
      }
      const auto known_end = static_cast<std::uint32_t>(std::min<std::uint64_t>(end, state));
      if (delete_range(ID{client, range.clock}, known_end - range.clock)) {
        changed = true;
      }
      if (end > state) {
        pending_deletes_.push_back(PendingDelete{client, known_end,
                                                 static_cast<std::uint32_t>(end - known_end)});
      }
    }
  }
  if (!streamed.incoming.empty()) {
    // Yjs merges the leftovers of an update into its pending update and re-applies that merged
    // update, so the copies an update repeats are dropped and overlaps are trimmed before anything
    // is integrated; integrating every copy would split items at origins only the duplicates
    // mention. The merged form also decides which boundaries a re-sent state keeps. An update that
    // arrives with nothing new to wait for leaves the pending list, and its order, alone.
    pending_structs_ =
        merge_pending_runs(std::move(pending_structs_), std::move(streamed.incoming), memory_);
    refresh_missing();
  }
  if (apply_pending()) {
    changed = true;
  }
  if (!changed) {
    applying_remote_ = was_applying;
    cancel_local();
    return {};
  }
  applying_remote_ = was_applying;
  finish_local();
  return {};
}

Doc::Take Doc::take_struct(Struct& value) {
  if (std::holds_alternative<Skip>(value)) {
    // Yjs reads updates with filterSkips: a Skip only marks clocks nobody has, so it never reaches the
    // store and never travels back out. Keeping one would re-send clocks yjs stays silent about.
    return Take::known;
  }
  const ID id = struct_id(value);
  const std::uint32_t length = struct_length(value);
  const std::uint32_t state = store_.state_of(id.client);
  const std::uint64_t end = std::uint64_t{id.clock} + length;
  if (end <= state) {
    // Yjs asks a struct for its missing origins before it decides the struct is a duplicate, and that
    // question splits the items the origins point into, so a duplicate can still cut an item in two.
    if (auto* item = std::get_if<Item>(&value)) {
      adopt_keys(*item);
      if (missing_client(*item)) {
        return Take::pending;
      }
      if (item->origin.has_value()) {
        clean_end(*item->origin);
      }
      if (item->right_origin.has_value()) {
        split_at(*item->right_origin);
      }
    }
    return Take::known;
  }
  if (id.clock > state) {
    return Take::pending;
  }
  const auto offset = static_cast<std::uint32_t>(state - id.clock);
  auto* item = std::get_if<Item>(&value);
  if (offset == 0) {
    if (item == nullptr) {
      store_.insert(std::move(value));
      invalidate_deletes();
      return Take::integrated;
    }
    adopt_keys(*item);
    if (missing_client(*item)) {
      return Take::pending;
    }
    integrate(std::move(*item));
    return Take::integrated;
  }
  if (item != nullptr) {
    adopt_keys(*item);
    Item shifted = shifted_item(*item, offset, memory_);
    if (missing_client(shifted)) {
      return Take::pending;
    }
    integrate(std::move(shifted));
    return Take::integrated;
  }
  if (const auto* gc = std::get_if<Gc>(&value)) {
    store_.insert(Gc{ID{id.client, state}, gc->len - offset});
    invalidate_deletes();
    return Take::integrated;
  }
  const auto* skip = std::get_if<Skip>(&value);
  store_.insert(Skip{ID{id.client, state}, skip->len - offset});
  invalidate_deletes();
  return Take::integrated;
}

bool Doc::apply_pending() {
  // Yjs retries its pending update only once a clock it waits for has arrived. Retrying an update
  // that still cannot land walks the whole pending list for nothing, and a chain of cross-client
  // structs turns that into a quadratic number of steps for one apply.
  const bool arrived = std::any_of(
      pending_missing_.begin(), pending_missing_.end(),
      [this](const std::pair<std::uint64_t, std::uint32_t>& entry) {
        return entry.second < store_.state_of(entry.first);
      });
  const bool integrated = arrived && resolve_pending_structs();
  return apply_pending_deletes() || integrated;
}

void Doc::refresh_missing() {
  pending_missing_.clear();
  for (std::size_t index = 0; index < pending_structs_.size();) {
    const ID at = struct_id(pending_structs_[index]);
    // Yjs records the clock before the first struct that could not land: the one the store has to
    // reach before a retry can do anything.
    pending_missing_.emplace_back(at.client, at.clock == 0 ? 0 : at.clock - 1);
    while (index < pending_structs_.size() && struct_id(pending_structs_[index]).client == at.client) {
      ++index;
    }
  }
}

std::optional<std::size_t> Doc::blocking_struct(ID missing) const {
  // The pending structs are sorted by client and clock and never overlap, so the struct holding a
  // clock is the last one that starts at or below it.
  const auto past = [](const Struct& value, ID id) {
    const ID at = struct_id(value);
    return at.client != id.client ? at.client < id.client : at.clock <= id.clock;
  };
  const auto first = std::upper_bound(
      pending_structs_.begin(), pending_structs_.end(), missing,
      [&past](ID id, const Struct& value) { return !past(value, id); });
  if (first == pending_structs_.begin()) {
    return std::nullopt;
  }
  const auto index = static_cast<std::size_t>(first - pending_structs_.begin() - 1);
  const ID at = struct_id(pending_structs_[index]);
  if (at.client != missing.client ||
      missing.clock >= std::uint64_t{at.clock} + struct_length(pending_structs_[index])) {
    return std::nullopt;
  }
  return index;
}

bool Doc::resolve_pending_structs() {
  // Yjs stacks the structs it cannot integrate and jumps to the struct its origin waits for, so a
  // chain resolves in one walk instead of one struct per pass over the whole list.
  enum class Mark : std::uint8_t { fresh, queued, done, blocked };
  bool integrated = false;
  std::pmr::vector<Mark> marks(pending_structs_.size(), Mark::fresh, memory_);
  std::pmr::vector<std::size_t> stack(memory_);
  for (std::size_t root = 0; root < pending_structs_.size(); ++root) {
    if (marks[root] != Mark::fresh) {
      continue;
    }
    marks[root] = Mark::queued;
    stack.push_back(root);
    while (!stack.empty()) {
      const std::size_t index = stack.back();
      const Take take = take_struct(pending_structs_[index]);
      if (take != Take::pending) {
        if (take == Take::integrated) {
          integrated = true;
        }
        marks[index] = Mark::done;
        stack.pop_back();
        continue;
      }
      const auto* item = std::get_if<Item>(&pending_structs_[index]);
      const std::optional<ID> missing = item != nullptr ? missing_id(*item) : std::nullopt;
      const std::optional<std::size_t> holder =
          missing.has_value() ? blocking_struct(*missing) : std::nullopt;
      if (holder.has_value() && marks[*holder] == Mark::fresh) {
        marks[*holder] = Mark::queued;
        stack.push_back(*holder);
        continue;
      }
      // The struct waits for something that is not pending either: it stays, and a later update is
      // the only thing that can move it. A struct that waits on itself is a cycle of the wire.
      marks[index] = Mark::blocked;
      stack.pop_back();
    }
  }
  std::size_t keep = 0;
  for (std::size_t index = 0; index < pending_structs_.size(); ++index) {
    if (marks[index] != Mark::blocked) {
      continue;
    }
    // A self move-assignment empties a pmr vector, so only shift when a slot was freed.
    if (keep != index) {
      pending_structs_[keep] = std::move(pending_structs_[index]);
    }
    ++keep;
  }
  pending_structs_.resize(keep);
  refresh_missing();
  return integrated;
}

void Doc::merge_pending_deletes() {
  if (pending_deletes_.size() < 2) {
    return;
  }
  // Yjs re-encodes its pending delete set, which sorts each client's ranges and merges the ones that
  // touch, and keeps the clients in the order they were first added. Two ranges that arrive apart
  // would otherwise be deleted separately, splitting a string item between the halves of a surrogate
  // pair where the merged range splits in front of it.
  struct Entry {
    PendingDelete range;
    std::size_t client_first;
  };
  std::pmr::vector<Entry> entries(memory_);
  entries.reserve(pending_deletes_.size());
  for (std::size_t index = 0; index < pending_deletes_.size(); ++index) {
    entries.push_back(Entry{pending_deletes_[index], index});
  }
  const auto by_client = [](const Entry& left, const Entry& right) {
    return left.range.client != right.range.client
               ? left.range.client < right.range.client
               : left.client_first < right.client_first;
  };
  std::sort(entries.begin(), entries.end(), by_client);
  for (std::size_t start = 0; start < entries.size();) {
    std::size_t end = start;
    while (end < entries.size() && entries[end].range.client == entries[start].range.client) {
      ++end;
    }
    // The entries of a client are ordered by their position in the list, so the first one is the
    // client's first appearance.
    const std::size_t client_first = entries[start].client_first;
    for (std::size_t index = start; index < end; ++index) {
      entries[index].client_first = client_first;
    }
    start = end;
  }
  std::sort(entries.begin(), entries.end(), [](const Entry& left, const Entry& right) {
    return left.client_first != right.client_first ? left.client_first < right.client_first
                                                   : left.range.clock < right.range.clock;
  });

  std::pmr::vector<PendingDelete> merged(memory_);
  merged.reserve(entries.size());
  for (const Entry& entry : entries) {
    if (!merged.empty() && merged.back().client == entry.range.client) {
      PendingDelete& last = merged.back();
      const std::uint64_t last_end = std::uint64_t{last.clock} + last.len;
      const std::uint64_t end = std::uint64_t{entry.range.clock} + entry.range.len;
      if (last_end >= entry.range.clock) {
        last.len = static_cast<std::uint32_t>(std::max(last_end, end) - last.clock);
        continue;
      }
    }
    merged.push_back(entry.range);
  }
  pending_deletes_ = std::move(merged);
}

bool Doc::apply_pending_deletes() {
  merge_pending_deletes();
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
    // A block reserved for a pending update has no structs yet and no clock to report.
    if (!block.structs.empty()) {
      (void)vector.set(block.client, store_.state_of(block.client));
    }
  }
  return vector;
}

Doc::TransactionGuard Doc::transact(const Any& origin) {
  TransactionGuard guard{lifetime_};
  if (local_depth_ == 0) {
    pending_origin_ = origin;
  }
  begin_local(true);
  return guard;
}

Doc::TransactionGuard::~TransactionGuard() {
  if (const std::shared_ptr<DocLifetime> block = lifetime_.lock()) {
    if (block->doc != nullptr) {
      block->doc->finish_local();
    }
  }
}

Doc::TransactionGuard& Doc::TransactionGuard::operator=(TransactionGuard&& other) noexcept {
  if (this != &other) {
    // The transaction this guard stood for ends here; only then does it take the other's place.
    if (const std::shared_ptr<DocLifetime> block = lifetime_.lock()) {
      if (block->doc != nullptr) {
        block->doc->finish_local();
      }
    }
    lifetime_ = std::move(other.lifetime_);
  }
  return *this;
}

void Doc::TransactionGuard::commit() {
  if (const std::shared_ptr<DocLifetime> block = lifetime_.lock()) {
    if (block->doc != nullptr) {
      block->doc->finish_local();
    }
  }
  lifetime_.reset();
}

const Any& Doc::origin() const {
  return active_origin_ != nullptr ? *active_origin_ : no_origin_;
}

std::vector<std::string> Doc::root_names() const {
  std::vector<std::string> names;
  for (const std::unique_ptr<Container>& box : containers_) {
    if (!box->parent.has_value()) {
      names.emplace_back(box->name);
    }
  }
  std::sort(names.begin(), names.end());
  return names;
}

namespace {

// sliceStruct: the tail of a struct that starts `diff` clocks later. Only the structs an update
// carries can be sliced here, so no parent or key has to be repaired.
Struct struct_tail(Struct value, std::uint32_t diff, std::pmr::memory_resource* memory) {
  if (auto* gc = std::get_if<Gc>(&value)) {
    gc->id.clock += diff;
    gc->len -= diff;
    return value;
  }
  if (auto* skip = std::get_if<Skip>(&value)) {
    skip->id.clock += diff;
    skip->len -= diff;
    return value;
  }
  Item& item = std::get<Item>(value);
  item.content = content_suffix(item.content, diff, memory);
  item.id.clock += diff;
  item.origin = ID{item.id.client, static_cast<std::uint32_t>(item.id.clock - 1)};
  return value;
}

// mergeUpdatesV2 walks two updates as runs: it writes the run whose first struct has the lowest
// clock and follows it while the clocks stay contiguous. A range that arrives twice therefore keeps
// the boundaries of the run that starts below the other copy, which is how a document that receives
// a coarse copy first and a finer one later ends up re-sending the finer one.
std::pmr::vector<Struct> merge_pending_runs(std::pmr::vector<Struct> older,
                                            std::pmr::vector<Struct> newer,
                                            std::pmr::memory_resource* memory) {
  const auto by_clock = [](const Struct& lhs, const Struct& rhs) {
    if (struct_client(lhs) != struct_client(rhs)) {
      return struct_client(lhs) < struct_client(rhs);
    }
    return struct_clock(lhs) < struct_clock(rhs);
  };
  const auto end_of = [](const Struct& value) {
    return std::uint64_t{struct_clock(value)} + struct_length(value);
  };
  std::stable_sort(older.begin(), older.end(), by_clock);
  std::stable_sort(newer.begin(), newer.end(), by_clock);
  std::pmr::vector<Struct> merged(memory);
  merged.reserve(older.size() + newer.size());
  const auto merge_client = [&](std::size_t old_begin, std::size_t old_end, std::size_t new_begin,
                                std::size_t new_end) {
    std::size_t i = old_begin;
    std::size_t j = new_begin;
    std::uint64_t cursor = 0;
    while (i < old_end || j < new_end) {
      while (i < old_end && end_of(older[i]) <= cursor) {
        ++i;
      }
      while (j < new_end && end_of(newer[j]) <= cursor) {
        ++j;
      }
      if (i == old_end && j == new_end) {
        return;
      }
      const bool from_old =
          j == new_end || (i < old_end && struct_clock(older[i]) <= struct_clock(newer[j]));
      std::size_t& index = from_old ? i : j;
      const std::size_t limit = from_old ? old_end : new_end;
      auto& source = from_old ? older : newer;
      Struct value = std::move(source[index++]);
      if (struct_clock(value) < cursor) {
        value = struct_tail(std::move(value), static_cast<std::uint32_t>(cursor - struct_clock(value)),
                            memory);
      }
      merged.push_back(std::move(value));
      std::uint64_t end = end_of(merged.back());
      while (index < limit && struct_clock(source[index]) == end) {
        merged.push_back(std::move(source[index++]));
        end = end_of(merged.back());
      }
      cursor = end;
    }
  };
  std::size_t old_index = 0;
  std::size_t new_index = 0;
  while (old_index < older.size() || new_index < newer.size()) {
    const std::uint64_t old_client = old_index < older.size() ? struct_client(older[old_index]) : 0;
    const std::uint64_t new_client = new_index < newer.size() ? struct_client(newer[new_index]) : 0;
    const std::uint64_t client = old_index == older.size() ? new_client
                                 : new_index == newer.size() ? old_client
                                                             : std::min(old_client, new_client);
    const auto not_client = [client](const Struct& value) { return struct_client(value) != client; };
    const std::size_t old_end = static_cast<std::size_t>(
        std::find_if(older.begin() + static_cast<std::ptrdiff_t>(old_index), older.end(), not_client) -
        older.begin());
    const std::size_t new_end = static_cast<std::size_t>(
        std::find_if(newer.begin() + static_cast<std::ptrdiff_t>(new_index), newer.end(), not_client) -
        newer.begin());
    merge_client(old_index, old_end, new_index, new_end);
    old_index = old_end;
    new_index = new_end;
  }
  return merged;
}

}

std::pmr::vector<Struct> Doc::merged_pending() const {
  std::pmr::vector<Struct> pending(pending_structs_.begin(), pending_structs_.end(), memory_);
  // Stable so that two copies of one struct id keep the order they arrived in and the first one is
  // the one kept below, as yjs keeps the first copy it decodes.
  std::stable_sort(pending.begin(), pending.end(), [](const Struct& lhs, const Struct& rhs) {
    if (struct_client(lhs) != struct_client(rhs)) {
      return struct_client(lhs) < struct_client(rhs);
    }
    return struct_clock(lhs) < struct_clock(rhs);
  });
  std::size_t write = 0;
  for (std::size_t read = 0; read < pending.size(); ++read) {
    Struct value = std::move(pending[read]);
    if (write != 0 && struct_client(pending[write - 1]) == struct_client(value)) {
      const Struct& kept = pending[write - 1];
      const std::uint64_t end = std::uint64_t{struct_clock(kept)} + struct_length(kept);
      if (end > struct_clock(value)) {
        const std::uint32_t diff =
            static_cast<std::uint32_t>(end - struct_clock(value));
        if (diff >= struct_length(value)) {
          continue;
        }
        value = struct_tail(std::move(value), diff, memory_);
      }
    }
    pending[write++] = std::move(value);
  }
  pending.resize(write);
  return pending;
}

std::pmr::vector<Struct> Doc::canonical_pending() const {
  std::pmr::vector<Struct> pending = merged_pending();
  // mergeUpdatesV2 fills a clock gap with a Skip: a client block is contiguous on the wire, so a
  // decoder would place everything after a hole at the clocks the hole shifted it to.
  std::pmr::vector<Struct> spaced(memory_);
  spaced.reserve(pending.size() * 2);
  const auto extend = [](Struct& target, const Struct& value) {
    if (auto* gc = std::get_if<Gc>(&target)) {
      const auto* other = std::get_if<Gc>(&value);
      if (other == nullptr) {
        return false;
      }
      gc->len += other->len;
      return true;
    }
    if (auto* skip = std::get_if<Skip>(&target)) {
      const auto* other = std::get_if<Skip>(&value);
      if (other == nullptr) {
        return false;
      }
      skip->len += other->len;
      return true;
    }
    return false;
  };
  for (Struct& value : pending) {
    if (!spaced.empty() && struct_client(spaced.back()) == struct_client(value)) {
      Struct& last = spaced.back();
      const std::uint64_t end = std::uint64_t{struct_clock(last)} + struct_length(last);
      if (end < struct_clock(value)) {
        spaced.push_back(Skip{ID{struct_client(value), static_cast<std::uint32_t>(end)},
                              static_cast<std::uint32_t>(struct_clock(value) - end)});
      } else if (end == struct_clock(value) && extend(last, value)) {
        continue;
      }
    }
    spaced.push_back(std::move(value));
  }
  return spaced;
}

void Doc::encode_state_as_update(Encoder& encoder, const StateVector& state) const {
  // encodeStateAsUpdateV2 sends what the document could not apply yet along with its own state: a
  // delete set for structs it never saw and the structs that are still waiting for their origin.
  if (pending_deletes_.empty()) {
    write_state_as_update(encoder, store_, deletes(), state, canonical_pending());
    return;
  }
  DeleteSet merged(memory_);
  merged.merge(deletes());
  for (const PendingDelete& entry : pending_deletes_) {
    merged.add(entry.client, entry.clock, entry.len);
  }
  write_state_as_update(encoder, store_, merged, state, canonical_pending());
}

std::vector<byte> Doc::encode_state_as_update(const StateVector& state) const {
  Encoder encoder(memory_);
  encode_state_as_update(encoder, state);
  return {encoder.bytes().begin(), encoder.bytes().end()};
}

std::string Doc::to_json(std::string_view root) const { return container_json(std::nullopt, root); }

void Doc::begin_local(bool local) {
  // Yjs transact nesting: a write inside an open transaction joins it. A transaction whose state was
  // already drained (a guard kept past a dispatch) must not be joined: without one, every write would
  // reach for transactions_.back() on an empty vector.
  if (transactions_.empty()) {
    local_depth_ = 0;
  } else if (local_depth_ > 0) {
    ++local_depth_;
    return;
  }
  ++local_depth_;
  StatePointer state = take_state();
  for (const StructStore::ClientStructs& block : store_.clients) {
    (void)state->before.set(block.client, store_.state_of(block.client));
  }
  state->local = local;
  state->origin = pending_origin_;
  pending_origin_ = Any{};
  transactions_.push_back(std::move(state));
}

bool Doc::local_transaction() const {
  return transactions_.empty() || transactions_.back()->local;
}

Doc::StatePointer Doc::take_state() {
  if (state_pool_.empty()) {
    return std::make_unique<TransactionState>(memory_);
  }
  StatePointer state = std::move(state_pool_.back());
  state_pool_.pop_back();
  state->before.clear();
  state->changed_keys.clear();
  state->changed_texts.clear();
  state->deletes.clear();
  state->deleted.clear();
  state->touched.clear();
  state->local = true;
  state->need_formatting_cleanup = false;
  state->origin = Any{};
  return state;
}

void Doc::recycle(StatePointer state) {
  state->before.clear();
  state->changed_keys.clear();
  state->changed_texts.clear();
  state->deletes.clear();
  state->deleted.clear();
  state->touched.clear();
  state_pool_.push_back(std::move(state));
}

DeleteSet& Doc::current_deletes() { return transactions_.back()->deletes; }

void Doc::note_touched(ID id) {
  if (!transactions_.empty()) {
    transactions_.back()->touched.push_back(id);
  }
}

std::pmr::vector<Doc::KeyChange>& Doc::current_keys() {
  return transactions_.back()->changed_keys;
}

void Doc::cancel_local() {
  if (local_depth_ > 1) {
    --local_depth_;
    return;
  }
  local_depth_ = 0;
  if (transactions_.empty()) {
    return;
  }
  StatePointer state = std::move(transactions_.back());
  transactions_.pop_back();
  // A split with nothing else to show for it still has to merge its halves back, as the cleanup of
  // a Yjs transaction does; nothing is emitted because nothing changed.
  if (!state->touched.empty()) {
    merge_structs(*state);
  }
  recycle(std::move(state));
}

// Cleanup runs oldest first, and a transaction opened while this one dispatches waits its turn, so
// an observer that edits the document sees its own changes as the next transaction.
void Doc::finish_local() {
  if (local_depth_ == 0) {
    return;
  }
  --local_depth_;
  if (local_depth_ != 0 || dispatching_) {
    return;
  }
  const std::shared_ptr<DocLifetime> guard = lifetime_;
  while (!transactions_.empty()) {
    StatePointer state = std::move(transactions_.front());
    transactions_.erase(transactions_.begin());
    run_cleanup(*state);
    if (guard->doc == nullptr) {
      // The document was destroyed by one of its own observers; its state dies with it.
      return;
    }
    recycle(std::move(state));
  }
}

namespace {

bool state_advanced(const StructStore& store, const StateVector& before) {
  for (const StructStore::ClientStructs& block : store.clients) {
    if (store.state_of(block.client) != before.get(block.client)) {
      return true;
    }
  }
  return false;
}

ID last_id(const Item& item) {
  return ID{item.id.client, item.id.clock + content_length(item.content) - 1};
}

}

void Doc::run_cleanup(TransactionState& state) {
  // A split alone changes no state and touches no key, but it leaves two halves that Yjs would
  // have merged again, so `touched` counts as a change.
  const bool changed = state_advanced(store_, state.before) || state.deletes.client_count() != 0 ||
                       !state.changed_keys.empty() || !state.changed_texts.empty() ||
                       !state.touched.empty();
  if (!changed) {
    return;
  }
  // Encoding the transaction's update is only worth it for an observer: a document nobody listens
  // to still runs the cleanup below.
  std::vector<byte> update;
  if (!observers_.empty()) {
    Encoder encoder(memory_);
    // Transaction.js writeStructsFromTransaction: the structs added since beforeState plus this
    // transaction's own delete set, never the store's.
    write_state_as_update(encoder, store_, state.deletes, state.before);
    update.assign(encoder.bytes().begin(), encoder.bytes().end());
  }
  dispatching_ = true;
  // Observers ask origin() for what the caller of transact() passed.
  active_origin_ = &state.origin;
  // A callback may destroy the document; the control block outlives it, so the checks below can ask
  // whether `this` is still a document before touching it again.
  const std::shared_ptr<DocLifetime> guard = lifetime_;
  // Observers see the transaction before cleanup throws content away, as Yjs fires them.
  dispatch_map_changes(state);
  if (guard->doc == nullptr) {
    return;
  }
  if (!text_observers_.empty()) {
    dispatch_text_changes(state);
  }
  if (guard->doc == nullptr) {
    return;
  }
  if (state.need_formatting_cleanup) {
    // Transaction.js runs this right after the observers, in a transaction of its own, and before
    // the garbage collection below.
    dispatching_ = false;
    cleanup_text_after_transaction(state);
    dispatching_ = true;
  }
  if (guard->doc == nullptr) {
    return;
  }
  // Transaction cleanup, in Yjs's order: throw deleted content away, then merge structs.
  if (gc_) {
    collect_garbage(state.deletes);
  }
  merge_structs(state);
  notify(update);
  if (guard->doc == nullptr) {
    return;
  }
  dispatching_ = false;
  active_origin_ = nullptr;
}

void Doc::dispatch_text_changes(const TransactionState& state) {
  for (const TextChange& change : state.changed_texts) {
    const Container* box = change.parent.has_value() ? find_container(change.parent, {})
                                                     : find_root(change.name);
    if (box == nullptr) {
      continue;
    }
    const std::vector<Any> delta = TextRef::delta(*this, *box, state.before, state.deletes);
    // A callback may observe or disconnect: dispatch over a snapshot, as Yjs does, and one
    // disconnected mid-dispatch is still called once.
    std::vector<std::pair<TextObserver, void*>> handlers;
    for (const TextObserverEntry& entry : text_observers_) {
      if (entry.parent == change.parent && entry.name == change.name && entry.handler != nullptr) {
        handlers.emplace_back(entry.handler, entry.context);
      }
    }
    // Holding the control block keeps it valid if a callback destroys the document.
    const std::shared_ptr<DocLifetime> lifetime = lifetime_;
    for (const auto& handler : handlers) {
      handler.first(handler.second, delta);
      if (lifetime->doc == nullptr) {
        return;
      }
    }
  }
}

void Doc::local_set(std::optional<ID> parent, std::string_view name, std::string_view key,
                    Content content) {
  begin_local();
  Container& box = parent.has_value() ? container_item(*parent) : container_root(name);
  const KeyIndex::Entry* existing = box.keys.entry(key);
  std::optional<ID> origin;
  if (existing != nullptr) {
    if (const Item* item = store_.item_at(existing->id)) {
      origin = last_id(*item);
    }
  }
  // A key that is already in the container is already interned; a new one is interned once here
  // rather than twice (once for the parent block, once for the key).
  const std::string_view stored_key = existing != nullptr ? existing->key : keys_.intern(key);
  Item item{};
  item.id = ID{client_id_, store_.state_of(client_id_)};
  item.origin = origin;
  item.parent = parent.has_value() ? Parent{ParentItem{*parent}} : Parent{ParentKey{box.name}};
  item.parent_sub = stored_key;
  item.content = std::move(content);
  integrate(std::move(item));
  finish_local();
}

void Doc::local_erase(std::optional<ID> parent, std::string_view name, std::string_view key) {
  begin_local();
  const Container* box = parent.has_value() ? find_container(parent, {}) : find_root(name);
  if (box != nullptr) {
    if (const ID* current = box->keys.find(key)) {
      if (Item* item = store_.item_at(*current); item != nullptr && !item->deleted) {
        delete_range(item->id, content_length(item->content));
      }
    }
  }
  finish_local();
}

void Doc::note_key_change(std::optional<ID> parent, std::string_view name, std::string_view key) {
  // Nothing observes this document, so the change set would only cost a string copy per write.
  if (map_observers_.empty()) {
    return;
  }
  current_keys().push_back(KeyChange{parent, std::pmr::string(name, memory_),
                                     std::pmr::string(key, memory_)});
}

std::uint64_t Doc::add_map_observer(std::optional<ID> parent, std::string_view name,
                                    MapObserver handler, void* context) {
  map_observers_.push_back(MapObserverEntry{++last_observer_, parent,
                                            std::pmr::string(name, memory_), handler, context});
  return last_observer_;
}

std::pmr::vector<Doc::TextChange>& Doc::current_texts() {
  return transactions_.back()->changed_texts;
}

Doc::TransactionState& Doc::current_state() {
  return *transactions_.back();
}

void Doc::note_text_change(std::optional<ID> parent, std::string_view name) {
  // Nothing observes this document, so the change set would only cost a string copy per write.
  if (text_observers_.empty()) {
    return;
  }
  for (const TextChange& change : current_texts()) {
    if (change.parent == parent && change.name == name) {
      return;
    }
  }
  current_texts().push_back(TextChange{parent, std::pmr::string(name, memory_)});
}

std::uint64_t Doc::add_text_observer(std::optional<ID> parent, std::string_view name,
                                     TextObserver handler, void* context) {
  text_observers_.push_back(TextObserverEntry{++last_observer_, parent,
                                              std::pmr::string(name, memory_), handler, context});
  return last_observer_;
}

// YEvent.keys: an item added by this transaction counts as an update when the value it replaced was
// deleted by the same transaction, and an add when nothing was replaced.
void Doc::dispatch_map_changes(const TransactionState& state) {
  if (map_observers_.empty()) {
    return;
  }
  // Same snapshot rule as notify: an observer may observe or unobserve during its own callback, and
  // one disconnected mid-dispatch is still called once in this dispatch, as Yjs's array copy does.
  const std::pmr::vector<MapObserverEntry> snapshot(map_observers_.begin(), map_observers_.end(),
                                                    memory_);
  // Holding the control block keeps it valid if a callback destroys the document.
  const std::shared_ptr<DocLifetime> lifetime = lifetime_;
  for (const MapObserverEntry& observer : snapshot) {
    if (observer.handler == nullptr) {
      continue;
    }
    const Container* box = observer.parent.has_value() ? find_container(observer.parent, {})
                                                       : find_root(observer.name);
    if (box == nullptr) {
      continue;
    }
    // YEvent.keys walks the changed set of the transaction, not every key of the type: a type with
    // thousands of keys would otherwise pay for all of them per observer.
    std::pmr::vector<MapChange> changes(memory_);
    for (const KeyChange& change : state.changed_keys) {
      if (change.parent != observer.parent ||
          (!observer.parent.has_value() && change.name != observer.name)) {
        continue;
      }
      // A key written twice in one transaction is one change.
      if (std::any_of(changes.begin(), changes.end(),
                      [&](const MapChange& seen) { return seen.key == change.key; })) {
        continue;
      }
      const ID* value = box->keys.find(change.key);
      if (value == nullptr) {
        continue;
      }
      const Item* item = store_.item_at(*value);
      if (item == nullptr) {
        continue;
      }
      const bool added = item->id.clock >= state.before.get(item->id.client);
      const bool deleted_now = state.deletes.contains(item->id);
      MapChange entry{std::pmr::string(change.key, memory_), MapAction::added, std::nullopt};
      if (added) {
        const Item* previous = item->left.has_value() ? store_.item_at(*item->left) : nullptr;
        while (previous != nullptr && previous->id.clock >= state.before.get(previous->id.client)) {
          previous = previous->left.has_value() ? store_.item_at(*previous->left) : nullptr;
        }
        const bool replaced = previous != nullptr && state.deletes.contains(previous->id);
        if (deleted_now) {
          if (!replaced) {
            continue;
          }
          entry.action = MapAction::removed;
        } else {
          entry.action = replaced ? MapAction::updated : MapAction::added;
        }
        if (replaced) {
          entry.old_value = item_any(*previous);
        }
      } else {
        if (!deleted_now) {
          continue;
        }
        entry.action = MapAction::removed;
        entry.old_value = item_any(*item);
      }
      changes.push_back(std::move(entry));
    }
    if (!changes.empty()) {
      observer.handler(observer.context, changes);
      if (lifetime->doc == nullptr) {
        return;
      }
    }
  }
}

std::optional<Any> Doc::content_any(const Content& content) const {
  switch (content_kind(content)) {
    case ContentKind::any: {
      const auto& values = std::get<ContentAny>(content).values;
      if (values.empty()) {
        return std::nullopt;
      }
      return values.back();
    }
    case ContentKind::string:
      return Any{std::string_view(std::get<ContentString>(content).text)};
    case ContentKind::binary: {
      const auto& bytes = std::get<ContentBinary>(content).bytes;
      return Any{Binary{std::pmr::vector<byte>(bytes.begin(), bytes.end(), memory_)}};
    }
    case ContentKind::json: {
      const auto& values = std::get<ContentJson>(content).values;
      if (values.empty()) {
        return std::nullopt;
      }
      return values.back();
    }
    case ContentKind::embed:
      return std::get<ContentEmbed>(content).embed;
    case ContentKind::type:
    case ContentKind::deleted:
    case ContentKind::format:
    case ContentKind::doc:
      return std::nullopt;
  }
  return std::nullopt;
}

std::optional<Any> Doc::item_any(const Item& item, std::uint32_t depth) const {
  // A nested type reads back as a snapshot of its live entries: Yjs hands out the live Y.Map, but a
  // replaced or deleted one has already lost its children, so the snapshot says the same thing.
  // Past max_any_depth the snapshot stops, because an Any that deep would recurse in its own copy
  // and destructor; a deeper map is still reachable through MapRef.
  if (content_kind(item.content) != ContentKind::type) {
    return content_any(item.content);
  }
  if (depth >= max_any_depth) {
    return std::nullopt;
  }
  return container_any(item.id, {}, depth + 1);
}

Any Doc::container_any(std::optional<ID> parent, std::string_view name, std::uint32_t depth) const {
  const Container* box = parent.has_value() ? find_container(parent, {}) : find_root(name);
  AnyMap entries{std::pmr::vector<std::pair<std::pmr::string, Any>>(memory_)};
  if (box != nullptr) {
    for (const KeyIndex::Entry& entry : box->keys.entries()) {
      const Item* item = store_.item_at(entry.id);
      if (item == nullptr || item->deleted) {
        continue;
      }
      std::optional<Any> value = item_any(*item, depth);
      if (value.has_value()) {
        entries.entries.emplace_back(entry.key, std::move(*value));
      }
    }
  }
  return Any{std::move(entries)};
}

std::string Doc::scalar_json(const Item& item) const {
  switch (content_kind(item.content)) {
    case ContentKind::any: {
      const auto& values = std::get<ContentAny>(item.content).values;
      return values.empty() ? "null" : ycpp::to_json(values.back());
    }
    case ContentKind::string:
      return to_json_string(std::get<ContentString>(item.content).text);
    case ContentKind::json: {
      const auto& values = std::get<ContentJson>(item.content).values;
      return values.empty() ? "null" : ycpp::to_json(values.back());
    }
    case ContentKind::embed:
      return ycpp::to_json(std::get<ContentEmbed>(item.content).embed);
    case ContentKind::binary: {
      // JSON.stringify of a Uint8Array is an object keyed by index, which is what to_json does.
      const auto& bytes = std::get<ContentBinary>(item.content).bytes;
      return ycpp::to_json(Any{Binary{std::pmr::vector<byte>(bytes.begin(), bytes.end())}});
    }
    case ContentKind::type:
    case ContentKind::deleted:
    case ContentKind::format:
    case ContentKind::doc:
      return "null";
  }
  return "null";
}

std::vector<Doc::JsonEntry> Doc::live_entries(const Container& box) const {
  std::vector<JsonEntry> entries;
  entries.reserve(box.keys.size());
  for (const KeyIndex::Entry& entry : box.keys.entries()) {
    const Item* item = store_.item_at(entry.id);
    if (item == nullptr || item->deleted) {
      continue;
    }
    entries.push_back(JsonEntry{entry.key, entry.id});
  }
  std::sort(entries.begin(), entries.end(),
            [](const JsonEntry& lhs, const JsonEntry& rhs) { return lhs.key < rhs.key; });
  return entries;
}

// Opens one object: "{}" when it holds nothing live, otherwise '{' and a frame on the stack.
void Doc::open_json_frame(std::vector<JsonFrame>& stack, std::string& json,
                          std::optional<ID> parent, std::string_view name) const {
  const Container* box = parent.has_value() ? find_container(parent, {}) : find_root(name);
  JsonFrame frame;
  if (box != nullptr) {
    frame.box = box;
    frame.entries = live_entries(*box);
  }
  if (frame.entries.empty()) {
    json += "{}";
    return;
  }
  json += '{';
  stack.push_back(std::move(frame));
}

// An explicit stack instead of a call per nested type: a document may nest as deep as a peer
// writes it, and recursion would run out of stack long before the wire does.
std::string Doc::container_json(std::optional<ID> parent, std::string_view name) const {
  std::string json;
  std::vector<JsonFrame> stack;
  open_json_frame(stack, json, parent, name);
  while (!stack.empty()) {
    JsonFrame& frame = stack.back();
    if (frame.index == frame.entries.size()) {
      json += '}';
      stack.pop_back();
      continue;
    }
    if (frame.index != 0) {
      json += ',';
    }
    const JsonEntry& entry = frame.entries[frame.index++];
    json += to_json_string(entry.key);
    json += ':';
    const Item* item = store_.item_at(entry.id);
    if (item != nullptr && content_kind(item->content) == ContentKind::type) {
      open_json_frame(stack, json, item->id, {});
      continue;
    }
    json += item != nullptr ? scalar_json(*item) : "null";
  }
  return json;
}

} 
