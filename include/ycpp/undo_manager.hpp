// yjs/src/utils/UndoManager.js
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/delete_set.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/id.hpp"

namespace ycpp {

struct Item;

// One undo step: what it deletes to undo, and what it must put back. Yjs StackItem.
struct StackItem {
  StackItem() = default;
  explicit StackItem(std::pmr::memory_resource* memory);
  StackItem(DeleteSet deletions, DeleteSet insertions,
            std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  DeleteSet deletions;
  DeleteSet insertions;
  // Yjs's meta Map<string, any>; the undo manager leaves it empty and a caller fills it.
  AnyMap meta;
  // A stable identity across the copies a manager makes, for a caller that attaches its own data to a
  // step (the Python binding's metadata object): a copy keeps it, a merge keeps the left one's.
  std::uint64_t uid = 0;

  // Yjs StackItem.merge: union the two items, then fold their meta. Without a handler a key the left
  // item already has keeps the left value, and `this` receives the result.
  void merge(const StackItem& other);
  static StackItem merge(const StackItem& left, const StackItem& right,
                         AnyMap (*meta_handler)(void* context, const AnyMap& left,
                                                const AnyMap& right) = nullptr,
                         void* context = nullptr);
};

enum class StackItemType { undo, redo };

// Yjs's 'stack-item-added' / '-popped' / '-updated' and 'stack-cleared' payloads.
enum class StackEventKind { added, popped, updated, cleared };

struct StackEvent {
  StackEventKind kind = StackEventKind::added;
  const StackItem* stack_item = nullptr;
  StackItemType type = StackItemType::undo;
  const Any* origin = nullptr;
};

using StackObserver = void (*)(void* context, const StackEvent& event);

// The type a scope names: a root type by name, or a nested type by the item that holds it. A whole
// document scope has neither, which no root name can stand for on its own.
struct TypeScope {
  std::optional<ID> parent;
  std::pmr::string name;
  bool entire_doc = false;

  bool operator==(const TypeScope&) const = default;
};

struct StackObserverEntry {
  std::uint64_t id = 0;
  StackObserver handler = nullptr;
  void* context = nullptr;
};

// The two Yjs filters, as C callbacks over the document: captureTransaction decides whether a
// transaction enters the stack, deleteFilter whether a struct the undo would delete may be.
using CaptureTransaction = bool (*)(void* context, const Doc& doc, const Any& origin);
using DeleteFilter = bool (*)(void* context, const ID& id);

// yjs/src/utils/UndoManager.js: records what a scope deletes, and puts it back on undo. Undo runs
// through the document's own transaction, so peers receive it like any other edit.
// UndoManager options. At namespace scope, not nested: a nested aggregate's default member
// initializers cannot be read from a default argument inside the enclosing class.
struct UndoOptions {
  // How long two edits stay in one stack item: a write less than this after the previous one is
  // folded into it. Yjs captureTimeout, in milliseconds.
  std::uint64_t capture_timeout = 500;
  // A map value the peer replaced is not put back by undo; Yjs ignoreRemoteMapChanges.
  bool ignore_remote_map_changes = false;
  // Yjs getUnixTime(), in milliseconds. Injected so a test can drive capture timeout without
  // sleeping; null reads a monotonic clock.
  std::uint64_t (*now)(void* context) = nullptr;
  void* now_context = nullptr;
};

class UndoManager {
public:
  explicit UndoManager(Doc& doc, UndoOptions options = UndoOptions{});
  UndoManager(const UndoManager&) = delete;
  UndoManager& operator=(const UndoManager&) = delete;
  ~UndoManager();

  // The type a scope names: a root type by name, or a nested type by the item that holds it. The
  // document itself is a scope of its own, which add_to_scope(Doc&) records.
  void add_to_scope(std::optional<ID> parent, std::string_view name);
  // Yjs getDeepChildrenTypes: the type and every type nested in it.
  void add_to_scope(Doc& doc);
  void expand_scope(std::optional<ID> parent, std::string_view name);

  // Origins the manager records. Yjs starts with {null}, the origin of a write with none, which is
  // what a local edit has.
  void add_tracked_origin(const Any& origin);
  void remove_tracked_origin(const Any& origin);

  void set_capture_transaction(CaptureTransaction filter, void* context = nullptr);
  void set_delete_filter(DeleteFilter filter, void* context = nullptr);

  // What undo and redo pass as the transaction origin, so an observer can tell an undo from a local
  // edit: the same value for one manager, and a different one for each.
  const Any& origin() const { return origin_; }
  // Replaces that token, and the tracked entry that names it. A caller that hashes its own origin
  // values (the Python binding) picks the token, so the value its observers see is the one it chose.
  void set_origin(const Any& origin);

  // Yjs initUndoStack/initRedoStack: steps a caller restored from a serialized stack.
  void push_undo(StackItem item);
  void push_redo(StackItem item);

  bool can_undo() const { return !undo_stack_.empty(); }
  bool can_redo() const { return !redo_stack_.empty(); }
  std::span<const StackItem> undo_stack() const { return undo_stack_; }
  std::span<const StackItem> redo_stack() const { return redo_stack_; }

  // False when there was nothing to undo, or when the step changed nothing: Yjs only pops an item it
  // performed.
  bool undo();
  bool redo();
  void clear(bool clear_undo = true, bool clear_redo = true);
  // Yjs stopCapturing: the next edit starts a new stack item.
  void stop_capturing();

  // Yjs 'stack-item-*' events. The id undoes the registration; unlike document observers these
  // hang off the manager, so a Connection would be tied to the wrong lifetime.
  std::uint64_t observe(StackObserver observer, void* context = nullptr);
  void remove_observer(std::uint64_t id);

private:
  friend class Doc;

  // Yjs afterTransactionHandler. Called by the document during transaction cleanup, before garbage
  // collection, so a struct the manager keeps is still there.
  void after_transaction(Doc& doc, Doc::TransactionState& state);

  bool in_scope(const Doc& doc, std::optional<ID> parent, std::string_view name) const;
  bool holds(const Doc& doc, const Item& item) const;
  // Whether any struct a clock span covers belongs to the scope. A delete range can span structs of
  // different parents, so the whole range decides, not just its first struct.
  bool holds_any_in(Doc& doc, std::uint64_t client, std::uint64_t start, std::uint64_t end) const;
  // Yjs keepItem: set the bit on the item and on every ancestor that does not already hold it.
  void keep(Doc& doc, const Item& item, bool value);
  // Yjs iterateDeletedStructs: split each delete range at its edges and hand out the structs it
  // covers, in the order the set names its clients.
  std::pmr::vector<const Struct*> deleted_structs(Doc& doc, const DeleteSet& set);
  // Yjs popStackItem: apply the next stack item that changes something, and report whether it did.
  bool pop_stack_item(Doc& doc, std::pmr::vector<StackItem>& stack, StackItemType type);
  // The body of one popStackItem pass: restore the stack item's deletions and delete its insertions.
  bool apply_stack_item(Doc& doc, const StackItem& item);
  // Yjs redoItem: write, under this document's client id, the item that replaces a deleted one.
  const Item* redo_item(Doc& doc, const Item& item, const std::pmr::vector<ID>& redo_ids,
                        const DeleteSet& insertions, bool ignore_remote, std::uint32_t depth);
  // The item a redo link names, split so it starts exactly there. Yjs getItemCleanStart.
  const Item* item_from_redone(Doc& doc, ID redone);
  // redoItem's neighbour search: the first item left or right of `from` whose parent item is the
  // one being redone, following redo links as Yjs does.
  const Item* trace_neighbour(Doc& doc, const Item* from, std::optional<ID> target_parent,
                              bool forward);
  void drop_keep(Doc& doc, const StackItem& item);
  // clear()'s half that needs the document: drop the keep bits of every step it drops.
  void drop_keep_of_stacks(Doc& doc, bool clear_undo, bool clear_redo);
  bool scope_touched(Doc& doc, const Doc::TransactionState& state) const;
  bool tracked(const Any& origin) const;
  void emit(StackEventKind kind, const StackItem* item, StackItemType type, const Any* origin);

  // The document this manager watches, or null once it is gone: a manager may outlive it. The block
  // is the one Doc hands out for its own lifetime, and a Doc move keeps it pointing at the live one.
  Doc* live_doc() const {
    const std::shared_ptr<DocLifetime> block = lifetime_.lock();
    return block ? block->doc : nullptr;
  }

  std::weak_ptr<DocLifetime> lifetime_;
  std::pmr::memory_resource* memory_ = std::pmr::new_delete_resource();
  UndoOptions options_;
  std::pmr::vector<TypeScope> scope_;
  std::pmr::vector<Any> tracked_origins_;
  CaptureTransaction capture_transaction_ = nullptr;
  void* capture_context_ = nullptr;
  DeleteFilter delete_filter_ = nullptr;
  void* delete_context_ = nullptr;
  std::pmr::vector<StackItem> undo_stack_;
  std::pmr::vector<StackItem> redo_stack_;
  // A stack item being applied, visible to observers through the popped event. Yjs currStackItem.
  const StackItem* current_ = nullptr;
  std::uint64_t last_change_ = 0;
  bool undoing_ = false;
  bool redoing_ = false;
  Any origin_;
  std::pmr::vector<StackObserverEntry> observers_;
  std::uint64_t last_observer_ = 0;
};

}
