// yjs/src/utils/Doc.js, with the apply path of yjs/src/utils/encoding.js applyUpdate
#include "ycpp/doc.hpp"
#include "ycpp/array.hpp"

#include "ycpp/text.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "ycpp/content.hpp"
#include "ycpp/item.hpp"
#include "ycpp/update.hpp"
#if YCPP_FEATURE_UNDO
#include "ycpp/undo_manager.hpp"
#endif

#include "update_shared.hpp"

namespace ycpp {

namespace {

Item shifted_item(const Item& item, std::uint32_t offset, std::pmr::memory_resource* memory) {
  Item shifted = item;
  shifted.id.clock += offset;
  shifted.origin = ID{item.id.client, static_cast<std::uint32_t>(shifted.id.clock - 1)};
  shifted.content = content_suffix(item.content, offset, memory);
  shifted.left = no_slot;
  shifted.right = no_slot;
  return shifted;
}

// createDeleteSetFromStructStore: deleted structs of a client become merged ranges. Fills `set` in
// place, so a document that re-derives its set after every write keeps the buffers it already has.
void write_delete_set(const StructStore& store, DeleteSet& set) {
  for (const StructStore::ClientStructs& block : store.clients) {
    std::optional<DeleteRange> run;
    // Appending each run and canonicalizing once is what decoding does; `add` would re-sort the
    // client list for every run, and a store can hold a run per cluster of deleted items.
    const auto flush = [&set, &run](std::uint64_t client) {
      if (!run) {
        return;
      }
      set.append_client(client).push_back(*run);
      run.reset();
    };
    for (const Struct& value : block.structs) {
      if (!is_deleted_struct(value)) {
        flush(block.client);
        continue;
      }
      const ID id = struct_id(value);
      const std::uint32_t len = struct_length(value);
      if (run && std::uint64_t{run->clock} + run->len == id.clock) {
        run->len += len;
      } else {
        flush(block.client);
        run = DeleteRange{id.clock, len};
      }
    }
    flush(block.client);
  }
  set.canonicalize();
}

}

// The delete set of the whole store, derived at most once per change to the deleted clocks.
const DeleteSet& Doc::deletes() const {
  if (!deletes_valid_) {
    deletes_cache_.clear();
    write_delete_set(store_, deletes_cache_);
    deletes_valid_ = true;
  }
  return deletes_cache_;
}

void Doc::invalidate_deletes() const { deletes_valid_ = false; }

// The redone map is sorted by (client, clock): one item per undone struct, so a binary search is
// cheaper than the index a slot-keyed table would need.
namespace {

bool redone_before(const std::pair<ID, ID>& entry, ID key) {
  return entry.first.client < key.client ||
         (entry.first.client == key.client && entry.first.clock < key.clock);
}

}  // namespace

const ID* Doc::redone_of(ID id) const {
  const auto found = std::lower_bound(redone_.begin(), redone_.end(), id, redone_before);
  return found != redone_.end() && found->first == id ? &found->second : nullptr;
}

void Doc::set_redone(ID id, ID target) {
  const auto found = std::lower_bound(redone_.begin(), redone_.end(), id, redone_before);
  if (found != redone_.end() && found->first == id) {
    found->second = target;
    return;
  }
  redone_.insert(found, std::pair<ID, ID>{id, target});
}

void Doc::forget_redone(ID id) {
  const auto found = std::lower_bound(redone_.begin(), redone_.end(), id, redone_before);
  if (found != redone_.end() && found->first == id) {
    redone_.erase(found);
  }
}

// yjs Item.followRedone: walk redo links while they last, carrying the offset the queried clock has
// inside each item. The step bound is the number of slots ever allocated, so a corrupted link cannot
// loop forever.
Doc::RedoneWalk Doc::follow_redone(ID id) const {
  RedoneWalk walk;
  for (std::size_t steps = 0; steps <= store_.slot_count(); ++steps) {
    id.clock = static_cast<std::uint32_t>(id.clock + walk.diff);
    const Item* item = store_.item_containing(id);
    if (item == nullptr) {
      // A link naming a struct that is gone (a Gc) means the redone content went with it: reporting
      // the previous hop would hand a stale item to the caller.
      return RedoneWalk{};
    }
    walk.item = item;
    walk.diff = id.clock - item->id.clock;
    const ID* link = redone_of(item->id);
    if (link == nullptr) {
      return walk;
    }
    id = *link;
  }
  return walk;
}

Doc::Doc(Doc&& other) noexcept
    : lifetime_(std::move(other.lifetime_)),
      client_id_(other.client_id_),
      subdoc_serial_(other.subdoc_serial_),
      gc_(other.gc_),
      memory_(other.memory_),
      store_(std::move(other.store_)),
      containers_(std::move(other.containers_)),
      keys_(std::move(other.keys_)),
      container_table_(std::move(other.container_table_)),
      pending_structs_(std::move(other.pending_structs_)),
      pending_missing_(std::move(other.pending_missing_)),
      redone_(std::move(other.redone_)),
      deletes_cache_(std::move(other.deletes_cache_)),
      deletes_valid_(other.deletes_valid_),
      pending_deletes_(std::move(other.pending_deletes_)),
      transactions_(std::move(other.transactions_)),
      state_pool_(std::move(other.state_pool_)),
      dispatching_(other.dispatching_),
      local_depth_(other.local_depth_),
      pending_origin_(std::move(other.pending_origin_)),
      active_origin_(nullptr),
      no_origin_(nullptr),
      map_observers_(std::move(other.map_observers_)),
      text_observers_(std::move(other.text_observers_)),
      array_observers_(std::move(other.array_observers_)),
#if YCPP_FEATURE_DEEP_OBSERVE
      deep_observers_(std::move(other.deep_observers_)),
#endif
#if YCPP_FEATURE_XML
      xml_observers_(std::move(other.xml_observers_)),
#endif
#if YCPP_FEATURE_SUBDOC
      subdocs_(std::move(other.subdocs_)),
      subdocs_observers_(std::move(other.subdocs_observers_)),
      guid_(std::move(other.guid_)),
      parent_item_(other.parent_item_),
      parent_lifetime_(std::move(other.parent_lifetime_)),
      should_load_(other.should_load_),
      auto_load_(other.auto_load_),
      destroyed_(other.destroyed_),
#endif
      observers_(std::move(other.observers_)),
      last_observer_(other.last_observer_),
      marker_clock_(other.marker_clock_),
      applying_remote_(other.applying_remote_)
#if YCPP_FEATURE_UNDO
      ,
      undo_managers_(std::move(other.undo_managers_))
#endif
{
  lifetime_->doc = this;
  // A key index points at the document's pool, whose address just changed with the document.
  for (const std::unique_ptr<Container>& box : containers_) {
    box->keys.rebind(&keys_);
  }
  // The moved-from document keeps a block of its own so its destructor has something to clear.
  other.lifetime_ = std::make_shared<DocLifetime>(DocLifetime{nullptr});
}

Doc& Doc::operator=(Doc&& other) noexcept {
  if (this != &other) {
    // Reusing the move constructor keeps one instantiation of every member move assignment out of
    // the image instead of a second hand-written copy of the same list.
    this->~Doc();
    ::new (static_cast<void*>(this)) Doc(std::move(other));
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
      redone_(memory),
      deletes_cache_(memory),
      pending_deletes_(memory),
      transactions_(memory),
      state_pool_(memory),
      map_observers_(memory),
      text_observers_(memory),
      array_observers_(memory),
#if YCPP_FEATURE_DEEP_OBSERVE
      deep_observers_(memory),
#endif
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
  const auto arrayed = std::find_if(array_observers_.begin(), array_observers_.end(),
                                    [id](const ArrayObserverEntry& observer) {
                                      return observer.id == id;
                                    });
  if (arrayed != array_observers_.end()) {
    array_observers_.erase(arrayed);
  }
#if YCPP_FEATURE_DEEP_OBSERVE
  const auto deep = std::find_if(deep_observers_.begin(), deep_observers_.end(),
                                 [id](const DeepObserverEntry& observer) {
                                   return observer.id == id;
                                 });
  if (deep != deep_observers_.end()) {
    deep_observers_.erase(deep);
  }
#endif
#if YCPP_FEATURE_XML
  const auto typed = std::find_if(xml_observers_.begin(), xml_observers_.end(),
                                  [id](const XmlObserverEntry& observer) {
                                    return observer.id == id;
                                  });
  if (typed != xml_observers_.end()) {
    xml_observers_.erase(typed);
  }
#endif
#if YCPP_FEATURE_SUBDOC
  const auto subdocs = std::find_if(subdocs_observers_.begin(), subdocs_observers_.end(),
                                    [id](const SubdocsObserverEntry& observer) {
                                      return observer.id == id;
                                    });
  if (subdocs != subdocs_observers_.end()) {
    subdocs_observers_.erase(subdocs);
  }
#endif
}

namespace {

template <class Entry>
bool holds_observer(const std::pmr::vector<Entry>& entries, std::uint64_t id) {
  for (const Entry& entry : entries) {
    if (entry.id == id) {
      return true;
    }
  }
  return false;
}

}

bool Doc::observer_registered(std::uint64_t id) const {
  if (holds_observer(observers_, id) || holds_observer(map_observers_, id) ||
      holds_observer(text_observers_, id) || holds_observer(array_observers_, id)) {
    return true;
  }
#if YCPP_FEATURE_DEEP_OBSERVE
  if (holds_observer(deep_observers_, id)) {
    return true;
  }
#endif
#if YCPP_FEATURE_XML
  if (holds_observer(xml_observers_, id)) {
    return true;
  }
#endif
#if YCPP_FEATURE_SUBDOC
  return holds_observer(subdocs_observers_, id);
#else
  return false;
#endif
}

void Doc::notify(std::span<const byte> update) {
  if (observers_.empty()) {
    return;
  }
  // Dispatch over a snapshot: a handler may add or remove listeners, and the vector must not move
  // under the loop. A listener disconnected before its turn is skipped, so a callback that freed
  // its context is never called with it.
  const std::pmr::vector<Observer> snapshot(observers_.begin(), observers_.end(), memory_);
  // Holding the control block keeps it alive if a handler destroys the document, so the check below
  // is safe; without it the loop would keep calling into freed state.
  const std::shared_ptr<DocLifetime> lifetime = lifetime_;
  for (const Observer& observer : snapshot) {
    if (observer.handler != nullptr && observer_registered(observer.id)) {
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
  std::pmr::vector<ID> waits;
  bool changed = false;
};

std::pmr::vector<Struct> merge_pending_runs(std::pmr::vector<Struct> older,
                                            std::pmr::vector<Struct> newer,
                                            std::pmr::memory_resource* memory);

}

std::expected<void, Error> Doc::apply_update(std::span<const byte> update) {
  return apply_streamed<UpdateDecoderV1>(update);
}

std::expected<void, Error> Doc::apply_update_v2(std::span<const byte> update,
                                                const Any& origin) {
  // A nested apply joins the open transaction, whose origin is already fixed; only the outer call
  // may set it, as transact does.
  if (local_depth_ == 0) {
    pending_origin_ = origin;
  }
  return apply_streamed<UpdateDecoderV2>(update);
}

template <class Codec>
std::expected<void, Error> Doc::apply_streamed(std::span<const byte> update) {
  begin_local(false);
  // A peer's structs invalidate the markers they land in front of, even when this apply runs
  // inside a user transaction (which would otherwise make the whole transaction look local).
  const bool was_applying = applying_remote_;
  applying_remote_ = true;
  StreamedApply streamed{this, std::pmr::vector<Struct>(memory_), std::pmr::vector<ID>(memory_),
                        false};
  auto deletes = update_detail::stream_update_codec<Codec>(
      update, memory_,
      // The structs are integrated as they are read: a full state never sits in a second store.
      +[](void* raw, Struct& value, bool) {
        auto* state = static_cast<StreamedApply*>(raw);
        // Taken before the struct is classified: a need this same update satisfies is already gone
        // by the time the stream ends, and the gate would never open for it.
        const ID wait = state->doc->waiting_id(value);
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
            state->waits.push_back(wait);
            break;
        }
      },
      &streamed, this);
  if (!deletes) {
    // stream_update validated the bytes before handing over any struct, so nothing was applied.
    applying_remote_ = was_applying;
    cancel_local();
    return std::unexpected(deletes.error());
  }
  bool changed = streamed.changed;
  // Yjs walks its delete set in the order the clients were added, and the rich-text cleanup depends
  // on that order, so the wire order is replayed rather than the sorted one.
  std::pmr::vector<std::pair<std::uint64_t, DeleteRange>> waiting(memory_);
  for (const std::uint64_t client : deletes->client_order()) {
    const std::uint32_t state = store_.state_of(client);
    for (const DeleteRange& range : deletes->ranges(client)) {
      const std::uint64_t end = std::uint64_t{range.clock} + range.len;
      if (range.clock >= state) {
        waiting.emplace_back(client, range);
        continue;
      }
      const auto known_end = static_cast<std::uint32_t>(std::min<std::uint64_t>(end, state));
      if (delete_range(ID{client, range.clock}, known_end - range.clock)) {
        changed = true;
      }
      if (end > state) {
        waiting.emplace_back(client, DeleteRange{known_end, static_cast<std::uint32_t>(end - known_end)});
      }
    }
  }
  for (const auto& [client, range] : waiting) {
    pending_deletes_.append_client(client).push_back(range);
  }
  if (!waiting.empty()) {
    pending_deletes_.canonicalize();
  }
  if (!streamed.incoming.empty()) {
    // Yjs merges the leftovers of an update into its pending update and re-applies that merged
    // update, so the copies an update repeats are dropped and overlaps are trimmed before anything
    // is integrated; integrating every copy would split items at origins only the duplicates
    // mention. The merged form also decides which boundaries a re-sent state keeps. An update that
    // arrives with nothing new to wait for leaves the pending list, and its order, alone.
    note_missing(streamed.waits);
    pending_structs_ =
        merge_pending_runs(std::move(pending_structs_), std::move(streamed.incoming), memory_);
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
  const bool resolved = pending_ready() && resolve_pending_structs();
  return apply_pending_deletes() || resolved;
}

bool Doc::pending_ready() const {
  // Yjs keeps, per pending run, the clock it waits for and retries once one of those clocks has
  // arrived. Comparing against those ids rather than "anything integrated" is what keeps a stream of
  // unrelated updates from rescanning the pending set.
  for (const ID& wait : pending_missing_) {
    if (std::uint64_t{store_.state_of(wait.client)} > wait.clock) {
      return true;
    }
  }
  return false;
}

void Doc::refresh_missing() {
  pending_missing_.clear();
  if (pending_structs_.empty()) {
    return;
  }
  pending_missing_.reserve(pending_structs_.size());
  for (const Struct& value : pending_structs_) {
    pending_missing_.push_back(waiting_id(value));
  }
  prune_missing();
}

void Doc::note_missing(std::span<const ID> waits) {
  pending_missing_.insert(pending_missing_.end(), waits.begin(), waits.end());
  prune_missing();
}

void Doc::prune_missing() {
  // Pending structs are held sorted by client and clock, so their waits usually arrive in order
  // already: one pass to check beats sorting the whole set again on every apply.
  const auto before = [](const ID& lhs, const ID& rhs) {
    return lhs.client != rhs.client ? lhs.client < rhs.client : lhs.clock < rhs.clock;
  };
  if (!std::is_sorted(pending_missing_.begin(), pending_missing_.end(), before)) {
    std::sort(pending_missing_.begin(), pending_missing_.end(), before);
  }
  // The first entry of a client carries the lowest clock: the gate opens as soon as any of its
  // waiting structs could land.
  std::size_t kept = 0;
  for (std::size_t read = 0; read < pending_missing_.size(); ++read) {
    if (kept != 0 && pending_missing_[kept - 1].client == pending_missing_[read].client) {
      continue;
    }
    if (kept != read) {
      pending_missing_[kept] = pending_missing_[read];
    }
    ++kept;
  }
  pending_missing_.resize(kept);
}

ID Doc::waiting_id(const Struct& value) const {
  if (const auto* item = std::get_if<Item>(&value); item != nullptr) {
    if (const std::optional<ID> missing = missing_id(*item); missing.has_value()) {
      return *missing;
    }
  }
  // The struct waits for an earlier clock of its own client, not for an origin.
  const std::uint64_t client = struct_client(value);
  return ID{client, store_.state_of(client)};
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
      std::optional<ID> missing = item != nullptr ? missing_id(*item) : std::nullopt;
      if (!missing.has_value()) {
        // The struct waits for an earlier clock of its own client, not for an origin: a block is
        // contiguous on the wire, so the clock the store expects next is the one to pull in first.
        const ID id = struct_id(pending_structs_[index]);
        missing = ID{id.client, store_.state_of(id.client)};
      }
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

bool Doc::apply_pending_deletes() {
  if (pending_deletes_.empty()) {
    return false;
  }
  bool progress = false;
  DeleteSet remaining(memory_);
  for (const DeleteClient& entry : pending_deletes_.clients()) {
    const std::uint32_t state = store_.state_of(entry.client);
    for (const DeleteRange& range : entry.ranges) {
      const std::uint64_t end = std::uint64_t{range.clock} + range.len;
      if (range.clock >= state) {
        remaining.append_client(entry.client).push_back(range);
        continue;
      }
      const auto known_end = static_cast<std::uint32_t>(std::min<std::uint64_t>(end, state));
      if (delete_range(ID{entry.client, range.clock}, known_end - range.clock)) {
        progress = true;
      }
      if (end > state) {
        remaining.append_client(entry.client).push_back(
            DeleteRange{known_end, static_cast<std::uint32_t>(end - known_end)});
      }
    }
  }
  remaining.canonicalize();
  pending_deletes_ = std::move(remaining);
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

std::vector<std::pair<std::string, std::uint32_t>> Doc::root_types() const {
  std::vector<std::pair<std::string, std::uint32_t>> roots;
  for (const std::unique_ptr<Container>& box : containers_) {
    if (!box->parent.has_value()) {
      roots.emplace_back(std::string(box->name), box->type_ref);
    }
  }
  std::sort(roots.begin(), roots.end());
  return roots;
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
  const auto end_of = [](const Struct& value) {
    return std::uint64_t{struct_clock(value)} + struct_length(value);
  };
  // The index tie-break keeps the two lists in the order they arrived, which is what the stable
  // sorts above bought; sorting indices keeps the comparison out of the struct variant. The client
  // is compared whole: Yjs allows client ids up to 2^53, and folding one into a packed key would
  // sort two different clients as the same run.
  const auto by_clock = [memory](std::pmr::vector<Struct> values) {
    std::pmr::vector<std::size_t> order(memory);
    order.reserve(values.size());
    for (std::size_t index = 0; index < values.size(); ++index) {
      order.push_back(index);
    }
    std::sort(order.begin(), order.end(), [&values](std::size_t left, std::size_t right) {
      const std::uint64_t left_client = struct_client(values[left]);
      const std::uint64_t right_client = struct_client(values[right]);
      if (left_client != right_client) {
        return left_client < right_client;
      }
      const std::uint32_t left_clock = struct_clock(values[left]);
      const std::uint32_t right_clock = struct_clock(values[right]);
      return left_clock != right_clock ? left_clock < right_clock : left < right;
    });
    std::pmr::vector<Struct> sorted(memory);
    sorted.reserve(order.size());
    for (const std::size_t index : order) {
      sorted.push_back(std::move(values[index]));
    }
    return sorted;
  };
  older = by_clock(std::move(older));
  newer = by_clock(std::move(newer));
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
  // `merge_pending_runs` keeps the list sorted by client then clock, and keeps the copy that
  // arrived first in front of a later one, so the first copy is the one kept below, as yjs keeps
  // the first copy it decodes.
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
  merged.merge(pending_deletes_);
  write_state_as_update(encoder, store_, merged, state, canonical_pending());
}

std::vector<byte> Doc::encode_state_as_update(const StateVector& state) const {
  Encoder encoder(memory_);
  encode_state_as_update(encoder, state);
  return {encoder.bytes().begin(), encoder.bytes().end()};
}

std::vector<byte> Doc::encode_state_as_update_v2(const StateVector& state) const {
  UpdateEncoderV2 codec(memory_);
  if (pending_deletes_.empty()) {
    update_detail::write_state_as_update(codec, store_, deletes(), state, canonical_pending());
    return codec.finish();
  }
  DeleteSet merged(memory_);
  merged.merge(deletes());
  merged.merge(pending_deletes_);
  update_detail::write_state_as_update(codec, store_, merged, state, canonical_pending());
  return codec.finish();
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
  state->origin = local_origin_.kind() == AnyKind::null ? pending_origin_ : local_origin_;
  pending_origin_ = Any{nullptr};
  transactions_.push_back(std::move(state));
}

void Doc::set_local_origin(const Any& origin) { local_origin_ = origin; }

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
  state->changed_lists.clear();
  state->changed_types.clear();
  state->deletes.clear();
  state->deleted.clear();
  state->touched.clear();
#if YCPP_FEATURE_SUBDOC
  state->subdocs_added.clear();
  state->subdocs_removed.clear();
  state->subdocs_loaded.clear();
#endif
  state->local = true;
  state->need_formatting_cleanup = false;
  state->origin = Any{};
  return state;
}

void Doc::recycle(StatePointer state) {
  state->before.clear();
  state->changed_keys.clear();
  state->changed_lists.clear();
  state->changed_types.clear();
  state->deletes.clear();
  state->deleted.clear();
  state->touched.clear();
#if YCPP_FEATURE_SUBDOC
  state->subdocs_added.clear();
  state->subdocs_removed.clear();
  state->subdocs_loaded.clear();
#endif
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

// Transaction.js runs the cleanup in a `finally`: an observer that throws must not leave the doc
// marked as dispatching, nor skip the garbage collection and the update event.
template <typename Exit>
struct ScopeExit {
  Exit exit;
  ~ScopeExit() { exit(); }
};

template <typename Exit>
ScopeExit<Exit> on_scope_exit(Exit exit) {
  return ScopeExit<Exit>{std::move(exit)};
}

}

void Doc::run_cleanup(TransactionState& state) {
  // A split alone changes no state and touches no key, but it leaves two halves that Yjs would
  // have merged again, so `touched` counts as a change.
  bool changed = state_advanced(store_, state.before) || state.deletes.client_count() != 0 ||
                 !state.changed_keys.empty() || !state.changed_lists.empty() ||
                 !state.touched.empty();
#if YCPP_FEATURE_SUBDOC
  // Loading or destroying a subdocument adds no struct and touches no key, yet its observers still
  // owe the transaction's subdocs event.
  changed = changed || !state.subdocs_added.empty() || !state.subdocs_removed.empty() ||
            !state.subdocs_loaded.empty();
#endif
  if (!changed) {
    return;
  }
  dispatching_ = true;
  // Observers ask origin() for what the caller of transact() passed.
  active_origin_ = &state.origin;
  // A callback may destroy the document; the control block outlives it, so the checks below can ask
  // whether `this` is still a document before touching it again.
  const std::shared_ptr<DocLifetime> guard = lifetime_;
  // Declared before the cleanup below, so it runs after it: the flags are the last thing restored.
  const auto restore_flags = on_scope_exit([this, guard] {
    if (guard->doc != nullptr) {
      dispatching_ = false;
      active_origin_ = nullptr;
    }
  });
  const auto finish = on_scope_exit([this, guard, &state] {
    if (guard->doc != nullptr) {
      finish_cleanup(state);
    }
  });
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
  if (!array_observers_.empty()) {
    dispatch_array_changes(state);
  }
  if (guard->doc == nullptr) {
    return;
  }
#if YCPP_FEATURE_XML
  if (!xml_observers_.empty()) {
    dispatch_xml_changes(state);
  }
  if (guard->doc == nullptr) {
    return;
  }
#endif
#if YCPP_FEATURE_DEEP_OBSERVE
  if (!deep_observers_.empty()) {
    dispatch_deep_changes(state);
  }
  if (guard->doc == nullptr) {
    return;
  }
#endif
#if YCPP_FEATURE_SUBDOC
  // Always, because erasing a subdocument's entry reports it through this scan, exactly as
  // ContentDoc.delete does in Yjs.
  if (!subdocs_.empty() || !state.subdocs_added.empty() || !state.subdocs_removed.empty() ||
      !state.subdocs_loaded.empty()) {
    dispatch_subdocs(state);
  }
  if (guard->doc == nullptr) {
    return;
  }
#endif
  if (state.need_formatting_cleanup) {
    // Transaction.js runs this right after the observers, in a transaction of its own, and before
    // the garbage collection below.
    dispatching_ = false;
    cleanup_text_after_transaction(state);
    dispatching_ = true;
  }
}

void Doc::finish_cleanup(TransactionState& state) {
#if YCPP_FEATURE_UNDO
  // Yjs runs afterTransaction listeners here: after the observers, and before garbage collection,
  // because an undo manager marks the content it still refers to as kept (Yjs Item.keep) right
  // there. A transaction one of them opens is queued behind this one and cleaned up by the outer
  // loop, as Yjs's transactionCleanups queue does.
  // A listener may destroy another manager, so iterate a snapshot and skip the ones already gone.
  const std::pmr::vector<UndoManager*> managers(undo_managers_, memory_);
  for (UndoManager* manager : managers) {
    const auto live = std::find(undo_managers_.begin(), undo_managers_.end(), manager);
    if (live == undo_managers_.end()) {
      continue;
    }
    manager->after_transaction(*this, state);
  }
#endif
  // Transaction.js cleanupTransactions, in order: the afterTransaction listeners first (the undo
  // managers above), then tryGcDeleteSet and tryMergeDeleteSet with the merges, and only then
  // writeUpdateMessageFromTransaction. Encoding before the cleanup sent content the transaction had
  // already deleted, and sent the items it added as several structs where Yjs sends one.
  // Transaction.js writeUpdateMessageFromTransaction: a transaction that added no struct and deleted
  // nothing has no update to send. A transaction opened only to split structs for a snapshot read
  // lands here, and its observers must not hear about it.
  const bool published = state_advanced(store_, state.before) || state.deletes.client_count() != 0;
  // Transaction cleanup, in Yjs's order: throw deleted content away, then merge structs.
  if (gc_) {
    collect_garbage(state.deletes);
  }
  merge_structs(state);
  std::vector<byte> update;
  // Encoded after the dispatch, so an observer registered while it ran still gets the bytes, and over
  // the cleaned-up store, which is the state the peers receive.
  if (published) {
    if (!observers_.empty()) {
      Encoder encoder(memory_);
      // Transaction.js writeStructsFromTransaction: the structs added since beforeState plus this
      // transaction's own delete set, never the store's.
      write_state_as_update(encoder, store_, state.deletes, state.before);
      update.assign(encoder.bytes().begin(), encoder.bytes().end());
    }
    notify(update);
  }
}

bool Doc::local_set(std::optional<ID> parent, std::string_view name, std::string_view key,
                    Content content) {
  if (!clock_room(content_length(content))) {
    return false;
  }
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
  const std::string_view stored_key =
      existing != nullptr ? keys_.text(existing->key_slot) : keys_.intern(key);
  Item item{};
  item.id = ID{client_id_, store_.state_of(client_id_)};
  item.origin = origin;
  item.parent = parent.has_value() ? Parent{ParentItem{*parent}} : Parent{ParentKey{box.name}};
  item.parent_sub = stored_key;
  item.content = std::move(content);
  integrate(std::move(item));
  finish_local();
  return true;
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
  bool observed = !map_observers_.empty();
#if YCPP_FEATURE_DEEP_OBSERVE
  observed = observed || !deep_observers_.empty();
#endif
#if YCPP_FEATURE_XML
  observed = observed || !xml_observers_.empty();
#endif
  if (!observed) {
    return;
  }
  note_type_change(parent, name);
  current_keys().push_back(KeyChange{parent, std::pmr::string(name, memory_),
                                     std::pmr::string(key, memory_)});
}

void Doc::note_type_change(std::optional<ID> parent, std::string_view name) {
  if (!transactions_.empty()) {
    for (const TypeRef& change : current_state().changed_types) {
      if (change.parent == parent && change.name == name) {
        return;
      }
    }
  }
  // Yjs's addChangedTypeToTransaction reports a type only when its item predates the transaction and
  // is still alive: a type this very change creates, or deletes, is reported through its parent.
  if (parent.has_value()) {
    const Item* item = store_.item_at(*parent);
    if (item == nullptr || item->deleted ||
        parent->clock >= current_state().before.get(parent->client)) {
      return;
    }
  }
  current_state().changed_types.push_back(
      TypeRef{parent, std::pmr::string(name, memory_)});
}

std::uint64_t Doc::add_map_observer(std::optional<ID> parent, std::string_view name,
                                    MapObserver handler, void* context) {
  map_observers_.push_back(MapObserverEntry{++last_observer_, parent,
                                            std::pmr::string(name, memory_), handler, context});
  return last_observer_;
}

#if YCPP_FEATURE_DEEP_OBSERVE
std::uint64_t Doc::add_deep_observer(std::optional<ID> parent, std::string_view name,
                                     DeepObserver handler, void* context) {
  deep_observers_.push_back(DeepObserverEntry{++last_observer_, parent,
                                              std::pmr::string(name, memory_), handler, context});
  return last_observer_;
}
#endif

std::uint32_t Doc::type_ref_of(std::optional<ID> parent, std::string_view name) const {
  if (parent.has_value()) {
    const Item* item = store_.item_at(*parent);
    if (item != nullptr) {
      if (const auto* type = std::get_if<ContentType>(&item->content)) {
        return type->type_ref;
      }
    }
  }
  const Container* box = parent.has_value() ? find_container(parent, {}) : find_root(name);
  return box == nullptr ? array_ref : box->type_ref;
}

#if YCPP_FEATURE_DEEP_OBSERVE
std::optional<std::pmr::vector<PathStep>> Doc::path_between(std::optional<ID> from_parent,
                                                            std::string_view from_name,
                                                            std::optional<ID> target_parent,
                                                            std::string_view target_name) const {
  std::pmr::vector<PathStep> reversed(memory_);
  // A parent chain cannot be longer than the store holds structs; the bound also stops a corrupted
  // parent link from looping.
  std::size_t steps = store_.slot_count() + 8;
  std::optional<ID> parent = target_parent;
  std::string_view name = target_name;
  while (steps != 0) {
    --steps;
    if (parent.has_value() && from_parent.has_value() && *parent == *from_parent) {
      std::pmr::vector<PathStep> path(memory_);
      path.assign(std::make_move_iterator(reversed.rbegin()),
                  std::make_move_iterator(reversed.rend()));
      return path;
    }
    if (!parent.has_value() && !from_parent.has_value() && name == from_name) {
      std::pmr::vector<PathStep> path(memory_);
      path.assign(std::make_move_iterator(reversed.rbegin()),
                  std::make_move_iterator(reversed.rend()));
      return path;
    }
    if (!parent.has_value()) {
      return std::nullopt;
    }
    const Item* type_item = store_.item_at(*parent);
    if (type_item == nullptr) {
      return std::nullopt;
    }
    if (type_item->parent_sub.has_value()) {
      reversed.push_back(PathStep{std::pmr::string(*type_item->parent_sub, memory_)});
    } else {
      const Parent& holder = type_item->parent;
      const ParentItem* item_parent = std::get_if<ParentItem>(&holder);
      const ParentKey* key_parent = std::get_if<ParentKey>(&holder);
      const Container* box =
          item_parent != nullptr
              ? find_container(item_parent->id, {})
              : (key_parent != nullptr ? find_root(key_parent->key) : nullptr);
      std::size_t index = 0;
      bool found = false;
      for (Slot cursor = box == nullptr ? no_slot : box->start; cursor != no_slot;) {
        const Item* item = store_.item_at_slot(cursor);
        if (item == nullptr) {
          break;
        }
        if (item->id == type_item->id) {
          found = true;
          break;
        }
        if (!item->deleted && content_countable(item->content)) {
          index += content_length(item->content);
        }
        cursor = item->right;
      }
      if (!found) {
        return std::nullopt;
      }
      reversed.push_back(PathStep{index});
    }
    const Parent& holder = type_item->parent;
    if (const auto* item_parent = std::get_if<ParentItem>(&holder)) {
      parent = item_parent->id;
      name = {};
    } else if (const auto* key_parent = std::get_if<ParentKey>(&holder)) {
      parent = std::nullopt;
      name = key_parent->key;
    } else {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

void Doc::dispatch_deep_changes(const TransactionState& state) {
  if (deep_observers_.empty()) {
    return;
  }
  // One changed type with the changes it carries; the path to it is per observer.
  struct Source {
    std::optional<ID> parent;
    std::pmr::string name;
    bool is_map = false;
    EventKind kind = EventKind::map;
    std::uint32_t type_ref = 0;
    bool children_changed = false;
    std::pmr::vector<MapChange> keys;
    std::pmr::vector<Any> delta;
  };
  std::pmr::vector<Source> sources(memory_);
  for (const TypeRef& type : state.changed_types) {
    if (type.parent.has_value()) {
      const Item* item = store_.item_at(*type.parent);
      if (item == nullptr || item->deleted) {
        continue;
      }
      // Yjs addChangedTypeToTransaction: a type created by this transaction is not reported, so
      // the content it brought in from its preliminary value is not a change of its own.
      if (item->id.clock >= state.before.get(item->id.client)) {
        continue;
      }
    }
    const bool is_map =
        std::any_of(state.changed_keys.begin(), state.changed_keys.end(),
                    [&](const KeyChange& change) {
                      return change.parent == type.parent &&
                             (type.parent.has_value() || change.name == type.name);
                    });
    const std::uint32_t type_ref = type_ref_of(type.parent, type.name);
    const bool is_text = type_ref == text_ref || type_ref == xml_text_ref;
    // YXmlEvent.childListChanged: an xml node reports its children separately from its attributes.
    const bool children_changed =
        std::any_of(state.changed_lists.begin(), state.changed_lists.end(),
                    [&](const ListChange& change) {
                      return change.parent == type.parent &&
                             (type.parent.has_value() || change.name == type.name);
                    });
    Source source{type.parent,
                  type.name,
                  is_map,
                  is_map ? EventKind::map
                         : (is_text ? EventKind::text : EventKind::array),
                  type_ref,
                  children_changed,
                  std::pmr::vector<MapChange>(memory_),
                  std::pmr::vector<Any>(memory_)};
    if (is_map) {
      source.keys = map_changes(state, type.parent, type.name);
    } else {
      const Container* box =
          type.parent.has_value() ? find_container(type.parent, {}) : find_root(type.name);
      if (box != nullptr) {
#if YCPP_FEATURE_TEXT
        if (source.kind == EventKind::text) {
          std::vector<Any> delta = TextRef::delta(*this, *box, state.before, state.deletes);
          source.delta.assign(delta.begin(), delta.end());
        }
#endif
#if YCPP_FEATURE_ARRAY
        if (source.kind == EventKind::array) {
          std::vector<Any> delta = ArrayRef::delta(*this, *box, state.before, state.deletes);
          source.delta.assign(delta.begin(), delta.end());
        }
#endif
      }
    }
    sources.push_back(std::move(source));
  }
  // Yjs transaction.changedParentTypes: for every changed type, the type and each ancestor, in the
  // order the changes were recorded. Deep observers are called in that order, not in registration
  // order, so a child's observers run before its parent's.
  struct Scope {
    std::optional<ID> parent;
    std::string_view name;
  };
  std::pmr::vector<Scope> ancestors(memory_);
  const auto remember = [&ancestors](std::optional<ID> parent, std::string_view name) {
    for (const Scope& scope : ancestors) {
      if (scope.parent == parent && (parent.has_value() || scope.name == name)) {
        return;
      }
    }
    ancestors.push_back(Scope{parent, name});
  };
  for (const TypeRef& type : state.changed_types) {
    if (type.parent.has_value()) {
      const Item* item = store_.item_at(*type.parent);
      if (item == nullptr || item->deleted) {
        continue;
      }
      // Skip the types this transaction created, as the sources above do.
      if (item->id.clock >= state.before.get(item->id.client)) {
        continue;
      }
    }
    std::optional<ID> parent = type.parent;
    std::string_view name = type.name;
    std::size_t steps = store_.slot_count() + 8;
    while (steps != 0) {
      --steps;
      remember(parent, name);
      if (!parent.has_value()) {
        break;
      }
      const Item* item = store_.item_at(*parent);
      if (item == nullptr) {
        break;
      }
      if (const auto* item_parent = std::get_if<ParentItem>(&item->parent)) {
        parent = item_parent->id;
        name = {};
      } else if (const auto* key_parent = std::get_if<ParentKey>(&item->parent)) {
        parent = std::nullopt;
        name = key_parent->key;
      } else {
        break;
      }
    }
  }
  // Same snapshot rule as the shallow dispatches: an observer may observe, unobserve or destroy the
  // document from its own callback.
  const std::pmr::vector<DeepObserverEntry> snapshot(deep_observers_.begin(), deep_observers_.end(),
                                                     memory_);
  const std::shared_ptr<DocLifetime> lifetime = lifetime_;
  for (const Scope& scope : ancestors) {
    if (scope.parent.has_value()) {
      const Item* item = store_.item_at(*scope.parent);
      if (item == nullptr || item->deleted) {
        continue;
      }
    }
    for (const DeepObserverEntry& observer : snapshot) {
      if (observer.handler == nullptr || observer.parent != scope.parent ||
          (!scope.parent.has_value() && observer.name != scope.name) ||
          !observer_registered(observer.id)) {
        continue;
      }
      std::pmr::vector<Event> events(memory_);
      for (const Source& source : sources) {
        std::optional<std::pmr::vector<PathStep>> path =
            path_between(scope.parent, scope.name, source.parent, source.name);
        if (!path.has_value()) {
          continue;
        }
        Event event(memory_);
        event.kind_ = source.kind;
        event.type_ref_ = source.type_ref;
        event.child_list_changed_ = source.children_changed;
        event.parent_ = source.parent;
        event.name_ = source.name;
        event.container_parent_ = source.parent;
        event.container_name_ = source.name;
#if YCPP_FEATURE_XML
        // YDeepEvent's target exposes only nodeName for an xml type: an element or a hook reports its
        // name, a fragment or a text reports none, and a root's alias is not part of that view.
        if (source.type_ref == xml_element_ref || source.type_ref == xml_hook_ref) {
          event.name_.clear();
          if (source.parent.has_value()) {
            const std::string node_name = xml_name(*source.parent);
            event.name_.assign(node_name.begin(), node_name.end());
          }
        } else if (source.type_ref == xml_fragment_ref || source.type_ref == xml_text_ref) {
          event.name_.clear();
        }
#endif
        event.path_ = std::move(*path);
        event.keys_ = source.keys;
        event.delta_ = source.delta;
        events.push_back(std::move(event));
      }
      if (events.empty()) {
        continue;
      }
      // YEvent: an ancestor's events come shortest path first, and equal lengths keep the order the
      // types were changed in.
      std::stable_sort(events.begin(), events.end(), [](const Event& left, const Event& right) {
        return left.path_.size() < right.path_.size();
      });
      observer.handler(observer.context, events);
      if (lifetime->doc == nullptr) {
        return;
      }
    }
  }
}
#endif

std::pmr::vector<Doc::ListChange>& Doc::current_lists() {
  return transactions_.back()->changed_lists;
}

Doc::TransactionState& Doc::current_state() {
  return *transactions_.back();
}

void Doc::note_list_change(std::optional<ID> parent, std::string_view name) {
  // Nothing observes this document, so the change set would only cost a string copy per write.
  bool observed = !text_observers_.empty() || !array_observers_.empty();
#if YCPP_FEATURE_DEEP_OBSERVE
  observed = observed || !deep_observers_.empty();
#endif
#if YCPP_FEATURE_XML
  observed = observed || !xml_observers_.empty();
#endif
  if (!observed) {
    return;
  }
  for (const ListChange& change : current_lists()) {
    if (change.parent == parent && change.name == name) {
      return;
    }
  }
  note_type_change(parent, name);
  current_lists().push_back(ListChange{parent, std::pmr::string(name, memory_)});
}

std::uint64_t Doc::add_text_observer(std::optional<ID> parent, std::string_view name,
                                     TextObserver handler, void* context) {
  text_observers_.push_back(TextObserverEntry{++last_observer_, parent,
                                              std::pmr::string(name, memory_), handler, context});
  return last_observer_;
}

std::uint64_t Doc::add_array_observer(std::optional<ID> parent, std::string_view name,
                                      ArrayObserver handler, void* context) {
  array_observers_.push_back(ArrayObserverEntry{++last_observer_, parent,
                                                std::pmr::string(name, memory_), handler, context});
  return last_observer_;
}

// YEvent.keys: an item added by this transaction counts as an update when the value it replaced was
// deleted by the same transaction, and an add when nothing was replaced.
std::pmr::vector<MapChange> Doc::map_changes(const TransactionState& state,
                                             std::optional<ID> parent,
                                             std::string_view name) const {
  std::pmr::vector<MapChange> changes(memory_);
  const Container* box = parent.has_value() ? find_container(parent, {}) : find_root(name);
  if (box == nullptr) {
    return changes;
  }
  // YEvent.keys walks the changed set of the transaction, not every key of the type: a type with
  // thousands of keys would otherwise pay for all of them per observer.
  for (const KeyChange& change : state.changed_keys) {
    if (change.parent != parent || (!parent.has_value() && change.name != name)) {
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
      const Item* previous = item->left == no_slot ? nullptr : store_.item_at_slot(item->left);
      while (previous != nullptr && previous->id.clock >= state.before.get(previous->id.client)) {
        previous = previous->left == no_slot ? nullptr : store_.item_at_slot(previous->left);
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
  return changes;
}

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
  // Transaction.js iterates transaction.changed: a type is reported once, in the order the
  // transaction first touched it, and one whose item this transaction deleted is skipped.
  for (const TypeRef& type : state.changed_types) {
    if (type.parent.has_value()) {
      const Item* item = store_.item_at(*type.parent);
      if (item == nullptr || item->deleted) {
        continue;
      }
    }
    for (const MapObserverEntry& observer : snapshot) {
      if (observer.handler == nullptr || observer.parent != type.parent ||
          (!type.parent.has_value() && observer.name != type.name) ||
          !observer_registered(observer.id)) {
        continue;
      }
      const std::pmr::vector<MapChange> changes = map_changes(state, type.parent, type.name);
      if (!changes.empty()) {
        observer.handler(observer.context, changes);
        if (lifetime->doc == nullptr) {
          return;
        }
      }
    }
  }
}

std::optional<Any> Doc::content_any(const Content& content) const {
  switch (content_kind(content)) {
    case ContentKind::any: {
      const ContentAny& values = std::get<ContentAny>(content);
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
  // A nested type reads back as a snapshot of its live contents: Yjs hands out the live Y.Map or
  // Y.Array, but a replaced or deleted one has already lost its children, so the snapshot says the
  // same thing. Past max_any_depth the snapshot stops, because an Any that deep would recurse in its
  // own copy and destructor; a deeper type is still reachable through MapRef or ArrayRef.
  if (content_kind(item.content) != ContentKind::type) {
    return content_any(item.content);
  }
  if (depth >= max_any_depth) {
    return std::nullopt;
  }
  return container_value(item.id, {}, std::get<ContentType>(item.content).type_ref, depth + 1);
}

Any Doc::container_value(std::optional<ID> parent, std::string_view name, std::uint32_t type_ref,
                         std::uint32_t depth) const {
  if (type_ref == array_ref) {
    return array_any(parent, name, depth);
  }
  if (type_ref == text_ref) {
    return Any{std::string_view(text_value(parent, name))};
  }
#if YCPP_FEATURE_XML
  // An xml node reads back the way Yjs's toJSON renders it: its toString.
  if (type_ref == xml_fragment_ref || type_ref == xml_element_ref || type_ref == xml_text_ref ||
      type_ref == xml_hook_ref) {
    return Any{std::pmr::string(xml_render(parent, name, type_ref, depth), memory_)};
  }
#endif
  return container_any(parent, name, depth);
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
        entries.entries.emplace_back(box->keys.key(entry), std::move(*value));
      }
    }
  }
  return Any{std::move(entries)};
}

std::string Doc::scalar_json(const Item& item) const {
  switch (content_kind(item.content)) {
    case ContentKind::any: {
      const ContentAny& values = std::get<ContentAny>(item.content);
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
    entries.push_back(JsonEntry{box.keys.key(entry), entry.id});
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
      const std::uint32_t type_ref = std::get<ContentType>(item->content).type_ref;
      if (type_ref == map_ref) {
        open_json_frame(stack, json, item->id, {});
      } else {
        // A text or array child renders its own shape; only a map has nested keys to walk.
        json += ycpp::to_json(container_value(item->id, {}, type_ref, 0));
      }
      continue;
    }
    json += item != nullptr ? scalar_json(*item) : "null";
  }
  return json;
}

} 
