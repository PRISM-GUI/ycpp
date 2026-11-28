// yjs/src/utils/UndoManager.js
#include "ycpp/undo_manager.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "text_shared.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/item.hpp"
#include "ycpp/store.hpp"

namespace ycpp {

namespace {

std::uint64_t monotonic_ms() {
  using Milliseconds = std::chrono::milliseconds;
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<Milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

ID last_id(const Item& item) {
  const std::uint32_t length = content_length(item.content);
  if (length <= 1) {
    return item.id;
  }
  return ID{item.id.client, static_cast<std::uint32_t>(item.id.clock + length - 1)};
}

DeleteSet clone_set(const DeleteSet& source, std::pmr::memory_resource* memory) {
  DeleteSet copy(memory);
  for (const std::uint64_t client : source.client_order()) {
    for (const DeleteRange& range : source.ranges(client)) {
      copy.add(client, range.clock, range.len);
    }
  }
  return copy;
}

bool contains_id(const std::pmr::vector<ID>& ids, ID id) {
  return std::find(ids.begin(), ids.end(), id) != ids.end();
}

bool stack_deleted(const std::pmr::vector<StackItem>& stack, ID id) {
  for (const StackItem& item : stack) {
    if (item.deletions.contains(id)) {
      return true;
    }
  }
  return false;
}

// Yjs's default StackItem.merge for meta: a key the left item holds keeps the left value.
AnyMap fold_meta(const AnyMap& left, const AnyMap& right) {
  AnyMap merged;
  merged.entries = left.entries;
  for (const auto& entry : right.entries) {
    const bool present = std::any_of(merged.entries.begin(), merged.entries.end(),
                                     [&entry](const auto& kept) { return kept.first == entry.first; });
    if (!present) {
      merged.entries.push_back(entry);
    }
  }
  return merged;
}

}

namespace {

std::atomic<std::uint64_t> next_stack_item_uid{0};

std::uint64_t fresh_stack_item_uid() { return ++next_stack_item_uid; }

}

StackItem::StackItem(std::pmr::memory_resource* memory)
    : deletions(memory), insertions(memory), meta{std::pmr::vector<std::pair<std::pmr::string, Any>>(memory)},
      uid(fresh_stack_item_uid()) {}

StackItem::StackItem(DeleteSet deletions_value, DeleteSet insertions_value,
                     std::pmr::memory_resource* memory)
    : deletions(std::move(deletions_value)), insertions(std::move(insertions_value)),
      meta{std::pmr::vector<std::pair<std::pmr::string, Any>>(memory)}, uid(fresh_stack_item_uid()) {}

void StackItem::merge(const StackItem& other) {
  deletions.merge(other.deletions);
  insertions.merge(other.insertions);
  for (const auto& entry : other.meta.entries) {
    const bool present = std::any_of(meta.entries.begin(), meta.entries.end(),
                                     [&entry](const auto& kept) { return kept.first == entry.first; });
    if (!present) {
      meta.entries.push_back(entry);
    }
  }
}

StackItem StackItem::merge(const StackItem& left, const StackItem& right,
                           AnyMap (*meta_handler)(void*, const AnyMap&, const AnyMap&),
                           void* context) {
  StackItem merged = left;
  merged.deletions.merge(right.deletions);
  merged.insertions.merge(right.insertions);
  merged.meta = meta_handler != nullptr ? meta_handler(context, left.meta, right.meta)
                                        : fold_meta(left.meta, right.meta);
  return merged;
}

UndoManager::UndoManager(Doc& doc, UndoOptions options)
    : lifetime_(doc.lifetime_), memory_(doc.memory()), options_(options), scope_(doc.memory()),
      tracked_origins_(doc.memory()), undo_stack_(doc.memory()), redo_stack_(doc.memory()),
      observers_(doc.memory()) {
  // Yjs tracks the manager object itself so an undo transaction is captured onto the other stack.
  // An Any has no object identity to share, so the manager's address stands in, unique per manager.
  origin_ = Any{static_cast<std::int64_t>(reinterpret_cast<std::intptr_t>(this))};
  tracked_origins_.push_back(Any{nullptr});
  tracked_origins_.push_back(origin_);
  doc.undo_managers_.push_back(this);
}

UndoManager::~UndoManager() {
  Doc* const doc = live_doc();
  if (doc == nullptr) {
    return;
  }
  const auto self = std::find(doc->undo_managers_.begin(), doc->undo_managers_.end(), this);
  if (self != doc->undo_managers_.end()) {
    doc->undo_managers_.erase(self);
  }
}

void UndoManager::set_origin(const Any& origin) {
  const auto known = std::find(tracked_origins_.begin(), tracked_origins_.end(), origin_);
  if (known != tracked_origins_.end()) {
    *known = origin;
  }
  origin_ = origin;
}

void UndoManager::push_undo(StackItem item) { undo_stack_.push_back(std::move(item)); }

void UndoManager::push_redo(StackItem item) { redo_stack_.push_back(std::move(item)); }

void UndoManager::add_to_scope(std::optional<ID> parent, std::string_view name) {
  TypeScope entry{parent, std::pmr::string(name, memory_), false};
  if (std::find(scope_.begin(), scope_.end(), entry) == scope_.end()) {
    scope_.push_back(std::move(entry));
  }
}

void UndoManager::add_to_scope(Doc& doc) {
  (void)doc;
  TypeScope entry{std::nullopt, std::pmr::string(memory_), true};
  if (std::find(scope_.begin(), scope_.end(), entry) == scope_.end()) {
    scope_.push_back(std::move(entry));
  }
}

void UndoManager::expand_scope(std::optional<ID> parent, std::string_view name) {
  add_to_scope(parent, name);
}

void UndoManager::add_tracked_origin(const Any& origin) {
  if (std::find(tracked_origins_.begin(), tracked_origins_.end(), origin) ==
      tracked_origins_.end()) {
    tracked_origins_.push_back(origin);
  }
}

void UndoManager::remove_tracked_origin(const Any& origin) {
  const auto entry = std::find(tracked_origins_.begin(), tracked_origins_.end(), origin);
  if (entry != tracked_origins_.end()) {
    tracked_origins_.erase(entry);
  }
}

void UndoManager::set_capture_transaction(CaptureTransaction filter, void* context) {
  capture_transaction_ = filter;
  capture_context_ = context;
}

void UndoManager::set_delete_filter(DeleteFilter filter, void* context) {
  delete_filter_ = filter;
  delete_context_ = context;
}

bool UndoManager::undo() {
  Doc* const doc = live_doc();
  if (doc == nullptr) {
    return false;
  }
  undoing_ = true;
  const bool changed = pop_stack_item(*doc, undo_stack_, StackItemType::undo);
  undoing_ = false;
  return changed;
}

bool UndoManager::redo() {
  Doc* const doc = live_doc();
  if (doc == nullptr) {
    return false;
  }
  redoing_ = true;
  const bool changed = pop_stack_item(*doc, redo_stack_, StackItemType::redo);
  redoing_ = false;
  return changed;
}

void UndoManager::drop_keep_of_stacks(Doc& doc, bool clear_undo, bool clear_redo) {
  if (clear_undo) {
    for (const StackItem& item : undo_stack_) {
      drop_keep(doc, item);
    }
  }
  if (clear_redo) {
    for (const StackItem& item : redo_stack_) {
      drop_keep(doc, item);
    }
  }
}

void UndoManager::clear(bool clear_undo, bool clear_redo) {
  if (!(clear_undo && can_undo()) && !(clear_redo && can_redo())) {
    return;
  }
  if (Doc* const doc = live_doc()) {
    const Doc::TransactionGuard guard = doc->transact(origin_);
    drop_keep_of_stacks(*doc, clear_undo, clear_redo);
  }
  if (clear_undo) {
    undo_stack_.clear();
  }
  if (clear_redo) {
    redo_stack_.clear();
  }
  emit(StackEventKind::cleared, nullptr, StackItemType::undo, nullptr);
}

void UndoManager::stop_capturing() { last_change_ = 0; }

std::uint64_t UndoManager::observe(StackObserver observer, void* context) {
  const std::uint64_t id = ++last_observer_;
  observers_.push_back(StackObserverEntry{id, observer, context});
  return id;
}

void UndoManager::remove_observer(std::uint64_t id) {
  for (auto entry = observers_.begin(); entry != observers_.end(); ++entry) {
    if (entry->id == id) {
      observers_.erase(entry);
      return;
    }
  }
}

void UndoManager::emit(StackEventKind kind, const StackItem* item, StackItemType type,
                       const Any* origin) {
  const StackEvent event{kind, item, type, origin};
  // A handler may register or remove observers, or destroy this manager: walk a snapshot and skip the
  // entries that are no longer registered.
  const std::pmr::vector<StackObserverEntry> snapshot(observers_, memory_);
  for (const StackObserverEntry& entry : snapshot) {
    const auto live = std::find_if(observers_.begin(), observers_.end(),
                                   [&entry](const StackObserverEntry& other) {
                                     return other.id == entry.id;
                                   });
    if (live == observers_.end()) {
      continue;
    }
    entry.handler(entry.context, event);
  }
}

bool UndoManager::in_scope(const Doc& doc, std::optional<ID> parent,
                           std::string_view name) const {
  for (const TypeScope& entry : scope_) {
    if (entry.entire_doc) {
      return true;
    }
  }
  std::optional<ID> walk_parent = parent;
  std::string_view walk_name = name;
  for (std::size_t steps = doc.store_.slot_count() + 1; steps != 0; --steps) {
    for (const TypeScope& entry : scope_) {
      if (entry.parent == walk_parent && (walk_parent.has_value() || entry.name == walk_name)) {
        return true;
      }
    }
    if (!walk_parent.has_value()) {
      return false;
    }
    const Item* holder = doc.store_.item_at(*walk_parent);
    if (holder == nullptr) {
      return false;
    }
    walk_name = text_detail::item_root_key(*holder);
    walk_parent = text_detail::item_parent_id(*holder);
  }
  return false;
}

bool UndoManager::holds(const Doc& doc, const Item& item) const {
  return in_scope(doc, text_detail::item_parent_id(item), text_detail::item_root_key(item));
}

void UndoManager::keep(Doc& doc, const Item& item, bool value) {
  const Item* node = &item;
  for (std::size_t steps = doc.store_.slot_count() + 1; node != nullptr && steps != 0; --steps) {
    Item* stored = doc.store_.item_at(node->id);
    if (stored == nullptr || stored->keep == value) {
      return;
    }
    stored->keep = value;
    const std::optional<ID> parent = text_detail::item_parent_id(*stored);
    node = parent.has_value() ? doc.store_.item_at(*parent) : nullptr;
  }
}

const Item* UndoManager::item_from_redone(Doc& doc, ID redone) {
  const std::optional<Slot> slot = doc.split_at(redone);
  return slot.has_value() ? doc.store_.item_at_slot(*slot) : nullptr;
}

std::pmr::vector<const Struct*> UndoManager::deleted_structs(Doc& doc, const DeleteSet& set) {
  std::pmr::vector<const Struct*> structs(doc.memory_);
  for (const std::uint64_t client : set.client_order()) {
    for (const DeleteRange& range : set.ranges(client)) {
      const std::uint64_t end = static_cast<std::uint64_t>(range.clock) + range.len;
      std::uint64_t clock = range.clock;
      while (clock < end) {
        const std::optional<Slot> slot = doc.split_at(ID{client, static_cast<std::uint32_t>(clock)});
        if (!slot.has_value()) {
          break;
        }
        std::uint32_t length = struct_length(doc.store_.at(*slot));
        if (clock + length > end) {
          doc.split_at(ID{client, static_cast<std::uint32_t>(end)});
          length = static_cast<std::uint32_t>(end - clock);
        }
        structs.push_back(&doc.store_.at(*slot));
        clock += length;
      }
    }
  }
  return structs;
}

bool UndoManager::apply_stack_item(Doc& doc, const StackItem& item) {
  bool performed = false;
  std::pmr::vector<ID> redo_ids(doc.memory_);
  std::pmr::vector<std::pair<ID, std::uint32_t>> to_delete(doc.memory_);

  for (const Struct* value : deleted_structs(doc, item.insertions)) {
    const Item* node = std::get_if<Item>(value);
    if (node == nullptr) {
      continue;
    }
    if (doc.redone_of(node->id) != nullptr) {
      const Doc::RedoneWalk walk = doc.follow_redone(node->id);
      if (walk.item == nullptr) {
        continue;
      }
      node = walk.item;
      if (walk.diff > 0) {
        node = item_from_redone(
            doc, ID{node->id.client, static_cast<std::uint32_t>(node->id.clock + walk.diff)});
      }
    }
    if (node == nullptr || !holds(doc, *node)) {
      continue;
    }
    if (node->deleted) {
      // The step's insertion is already gone: Yjs skips it, and if nothing else in the step changes
      // anything the step counts as not performed and is dropped.
      continue;
    }
    to_delete.emplace_back(node->id, content_length(node->content));
  }

  for (const Struct* value : deleted_structs(doc, item.deletions)) {
    const Item* node = std::get_if<Item>(value);
    if (node == nullptr || !holds(doc, *node) || item.insertions.contains(node->id)) {
      continue;
    }
    if (!contains_id(redo_ids, node->id)) {
      redo_ids.push_back(node->id);
    }
  }

  for (const ID& id : redo_ids) {
    const Item* node = doc.store_.item_at(id);
    if (node != nullptr &&
        redo_item(doc, *node, redo_ids, item.insertions, options_.ignore_remote_map_changes, 0) !=
            nullptr) {
      performed = true;
    }
  }

  // Children before parents, so a delete filter still sees the content it inspects.
  for (auto entry = to_delete.rbegin(); entry != to_delete.rend(); ++entry) {
    if (delete_filter_ != nullptr && !delete_filter_(delete_context_, entry->first)) {
      continue;
    }
    if (doc.delete_range(entry->first, entry->second)) {
      performed = true;
    }
  }
  return performed;
}

bool UndoManager::pop_stack_item(Doc& doc, std::pmr::vector<StackItem>& stack, StackItemType type) {
  StackItem popped(doc.memory_);
  {
    const Doc::TransactionGuard guard = doc.transact(origin_);
    while (!stack.empty() && current_ == nullptr) {
      popped = std::move(stack.back());
      stack.pop_back();
      current_ = apply_stack_item(doc, popped) ? &popped : nullptr;
    }
    if (current_ != nullptr) {
      // Yjs drops the search markers of every changed list; a cache, so all of them will do.
      for (const std::unique_ptr<Doc::Container>& box : doc.containers_) {
        box->markers.clear();
      }
    }
  }
  const bool changed = current_ != nullptr;
  if (changed) {
    // Yjs's event names the stack the item came from: an undone step reports `undo`.
    emit(StackEventKind::popped, &popped, type, &origin_);
    current_ = nullptr;
  }
  return changed;
}

const Item* UndoManager::redo_item(Doc& doc, const Item& item, const std::pmr::vector<ID>& redo_ids,
                                   const DeleteSet& insertions, bool ignore_remote,
                                   std::uint32_t depth) {
  if (const ID* redone = doc.redone_of(item.id)) {
    return item_from_redone(doc, *redone);
  }
  const std::optional<ID> parent_id = text_detail::item_parent_id(item);
  const Item* parent_item = parent_id.has_value() ? doc.store_.item_at(*parent_id) : nullptr;
  if (parent_item != nullptr && parent_item->deleted) {
    if (doc.redone_of(parent_item->id) == nullptr) {
      const bool redoable = contains_id(redo_ids, parent_item->id);
      if (!redoable || depth >= 64 ||
          redo_item(doc, *parent_item, redo_ids, insertions, ignore_remote, depth + 1) == nullptr) {
        return nullptr;
      }
    }
    for (std::size_t steps = doc.store_.slot_count(); steps != 0; --steps) {
      const ID* redone = doc.redone_of(parent_item->id);
      if (redone == nullptr) {
        break;
      }
      parent_item = item_from_redone(doc, *redone);
      if (parent_item == nullptr) {
        return nullptr;
      }
    }
    if (parent_item->deleted) {
      return nullptr;
    }
  }

  const std::optional<ID> target_parent =
      parent_item != nullptr ? std::optional<ID>(parent_item->id) : std::nullopt;
  Doc::Container& box = parent_item != nullptr ? doc.container_item(parent_item->id)
                                               : doc.container_root(text_detail::item_root_key(item));
  const Item* left = nullptr;
  const Item* right = nullptr;

  if (item.parent_sub.has_value()) {
    if (item.right != no_slot && !ignore_remote) {
      const Item* cursor_item = &item;
      Slot cursor = item.right;
      for (std::size_t steps = doc.store_.slot_count(); cursor_item != nullptr && cursor != no_slot &&
                                                        steps != 0;
           --steps) {
        const ID next_id = struct_id(doc.store_.at(cursor));
        const bool removed = doc.redone_of(next_id) != nullptr || insertions.contains(next_id) ||
                             stack_deleted(undo_stack_, next_id) ||
                             stack_deleted(redo_stack_, next_id);
        if (!removed) {
          break;
        }
        cursor_item = doc.store_.item_at_slot(cursor);
        if (cursor_item == nullptr) {
          break;
        }
        cursor = cursor_item->right;
        for (std::size_t inner = doc.store_.slot_count(); inner != 0; --inner) {
          const ID* redone = doc.redone_of(cursor_item->id);
          if (redone == nullptr) {
            break;
          }
          cursor_item = item_from_redone(doc, *redone);
          if (cursor_item == nullptr) {
            break;
          }
          cursor = cursor_item->right;
        }
      }
      if (cursor_item != nullptr && cursor != no_slot) {
        return nullptr;
      }
      left = cursor_item;
    } else {
      const ID* current = box.keys.find(*item.parent_sub);
      left = current != nullptr ? doc.store_.item_at(*current) : nullptr;
    }
    // Yjs #757: an origin in another parent would mislead the peers that integrate this item.
    if (left != nullptr && text_detail::item_parent_id(*left) != target_parent) {
      const ID* current = box.keys.find(*item.parent_sub);
      left = current != nullptr ? doc.store_.item_at(*current) : nullptr;
    }
  } else {
    left = item.left != no_slot ? doc.store_.item_at_slot(item.left) : nullptr;
    right = &item;
    left = trace_neighbour(doc, left, target_parent, false);
    right = trace_neighbour(doc, right, target_parent, true);
  }

  Item redone_item{};
  redone_item.id = ID{doc.client_id_, doc.store_.state_of(doc.client_id_)};
  redone_item.origin = left != nullptr ? std::optional<ID>(last_id(*left)) : std::nullopt;
  redone_item.right_origin = right != nullptr ? std::optional<ID>(right->id) : std::nullopt;
  redone_item.parent = parent_item != nullptr ? Parent{ParentItem{parent_item->id}}
                                              : Parent{ParentKey{text_detail::item_root_key(item)}};
  redone_item.parent_sub = item.parent_sub;
  redone_item.content = content_suffix(item.content, 0, doc.memory_);
  redone_item.keep = true;
  doc.set_redone(item.id, redone_item.id);
  if (parent_item != nullptr) {
    keep(doc, *parent_item, true);
  }
  const Slot slot = doc.integrate(std::move(redone_item));
  return slot == no_slot ? nullptr : doc.store_.item_at_slot(slot);
}

const Item* UndoManager::trace_neighbour(Doc& doc, const Item* from,
                                         std::optional<ID> target_parent, bool forward) {
  for (std::size_t steps = doc.store_.slot_count(); from != nullptr && steps != 0; --steps) {
    const Item* trace = from;
    for (std::size_t inner = doc.store_.slot_count(); trace != nullptr; --inner) {
      if (text_detail::item_parent_id(*trace) == target_parent) {
        return trace;
      }
      if (inner == 0) {
        return nullptr;
      }
      const ID* redone = doc.redone_of(trace->id);
      trace = redone != nullptr ? item_from_redone(doc, *redone) : nullptr;
    }
    const Slot next = forward ? from->right : from->left;
    from = next != no_slot ? doc.store_.item_at_slot(next) : nullptr;
  }
  return nullptr;
}

void UndoManager::drop_keep(Doc& doc, const StackItem& item) {
  for (const Struct* value : deleted_structs(doc, item.deletions)) {
    const Item* node = std::get_if<Item>(value);
    if (node != nullptr && holds(doc, *node)) {
      keep(doc, *node, false);
    }
  }
}

bool UndoManager::holds_any_in(Doc& doc, std::uint64_t client, std::uint64_t start,
                               std::uint64_t end) const {
  const StructStore::ClientStructs* block = doc.store_.find(client);
  if (block == nullptr || end <= start) {
    return false;
  }
  for (std::size_t index = struct_index_at(*block, static_cast<std::uint32_t>(start));
       index < block->structs.size(); ++index) {
    const Struct& value = block->structs[index];
    if (struct_clock(value) >= end) {
      break;
    }
    const Item* node = std::get_if<Item>(&value);
    if (node != nullptr && holds(doc, *node)) {
      return true;
    }
  }
  return false;
}

bool UndoManager::scope_touched(Doc& doc, const Doc::TransactionState& state) const {
  if (scope_.empty()) {
    return false;
  }
  for (const TypeScope& entry : scope_) {
    if (entry.entire_doc) {
      return true;
    }
  }
  for (const StructStore::ClientStructs& block : doc.store_.clients) {
    const std::uint32_t start = state.before.get(block.client);
    const std::uint32_t end = doc.store_.state_of(block.client);
    if (end <= start || block.structs.empty()) {
      continue;
    }
    if (holds_any_in(doc, block.client, start, end)) {
      return true;
    }
  }
  for (const std::uint64_t client : state.deletes.client_order()) {
    for (const DeleteRange& range : state.deletes.ranges(client)) {
      if (holds_any_in(doc, client, range.clock, std::uint64_t{range.clock} + range.len)) {
        return true;
      }
    }
  }
  return false;
}

void UndoManager::after_transaction(Doc& doc, Doc::TransactionState& state) {
  if (capture_transaction_ != nullptr &&
      !capture_transaction_(capture_context_, doc, state.origin)) {
    return;
  }
  if (!scope_touched(doc, state)) {
    return;
  }
  // Yjs also matches a tracked constructor against the origin object; an Any has no type identity.
  if (state.origin.kind() == AnyKind::undefined ||
      std::find(tracked_origins_.begin(), tracked_origins_.end(), state.origin) ==
          tracked_origins_.end()) {
    return;
  }

  if (undoing_) {
    stop_capturing();
  } else if (!redoing_) {
    clear(false, true);
  }
  std::pmr::vector<StackItem>& stack = undoing_ ? redo_stack_ : undo_stack_;
  StackItem step(doc.memory_);
  step.deletions = clone_set(state.deletes, doc.memory_);
  for (const StructStore::ClientStructs& block : doc.store_.clients) {
    const std::uint32_t start = state.before.get(block.client);
    const std::uint32_t end = doc.store_.state_of(block.client);
    if (end > start) {
      step.insertions.add(block.client, start, end - start);
    }
  }

  const std::uint64_t now =
      options_.now != nullptr ? options_.now(options_.now_context) : monotonic_ms();
  const bool folding = last_change_ != 0 && now - last_change_ < options_.capture_timeout &&
                       !stack.empty() && !undoing_ && !redoing_;
  bool added = false;
  if (folding) {
    StackItem& last = stack.back();
    last.deletions.merge(step.deletions);
    last.insertions.merge(step.insertions);
  } else {
    stack.push_back(std::move(step));
    added = true;
  }
  if (!undoing_ && !redoing_) {
    last_change_ = now;
  }

  for (const Struct* value : deleted_structs(doc, state.deletes)) {
    const Item* node = std::get_if<Item>(value);
    if (node != nullptr && holds(doc, *node)) {
      keep(doc, *node, true);
    }
  }
  // An undo records its own inverse on the redo stack, and reports it like any other step.
  emit(added ? StackEventKind::added : StackEventKind::updated, &stack.back(),
       undoing_ ? StackItemType::redo : StackItemType::undo, &state.origin);
}
}
