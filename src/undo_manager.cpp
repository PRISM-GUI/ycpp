// yjs/src/utils/UndoManager.js
#include "ycpp/undo_manager.hpp"

#include <memory_resource>
#include <optional>
#include <span>
#include <string_view>

#include "ycpp/doc.hpp"
#include "ycpp/item.hpp"

namespace ycpp {

// simplify: every function below except the observers is a stub returning a wrong value; the port
// itself lands with the implementation step.

StackItem::StackItem(std::pmr::memory_resource* memory)
    : deletions(memory), insertions(memory) {}

StackItem::StackItem(DeleteSet deletions_value, DeleteSet insertions_value,
                     std::pmr::memory_resource* memory)
    : deletions(std::move(deletions_value)), insertions(std::move(insertions_value)) {
  (void)memory;
}

void StackItem::merge(const StackItem& other) { (void)other; }

StackItem StackItem::merge(const StackItem& left, const StackItem& right,
                           AnyMap (*meta_handler)(void*, const AnyMap&, const AnyMap&),
                           void* context) {
  (void)left;
  (void)right;
  (void)meta_handler;
  (void)context;
  return StackItem{};
}

UndoManager::UndoManager(Doc& doc, UndoOptions options) : doc_(&doc), options_(options) {
  origin_ = Any{static_cast<std::int64_t>(0)};
}

UndoManager::~UndoManager() = default;

void UndoManager::add_to_scope(std::optional<ID> parent, std::string_view name) {
  (void)parent;
  (void)name;
}

void UndoManager::add_to_scope(Doc& doc) { (void)doc; }

void UndoManager::expand_scope(std::optional<ID> parent, std::string_view name) {
  (void)parent;
  (void)name;
}

void UndoManager::add_tracked_origin(const Any& origin) { (void)origin; }

void UndoManager::remove_tracked_origin(const Any& origin) { (void)origin; }

void UndoManager::set_capture_transaction(CaptureTransaction filter, void* context) {
  capture_transaction_ = filter;
  capture_context_ = context;
}

void UndoManager::set_delete_filter(DeleteFilter filter, void* context) {
  delete_filter_ = filter;
  delete_context_ = context;
}

bool UndoManager::undo() { return false; }

bool UndoManager::redo() { return false; }

void UndoManager::clear(bool clear_undo, bool clear_redo) {
  (void)clear_undo;
  (void)clear_redo;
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

void UndoManager::after_transaction(Doc& doc, Doc::TransactionState& state) {
  (void)doc;
  (void)state;
}

bool UndoManager::in_scope(const Doc& doc, std::optional<ID> parent, std::string_view name) const {
  (void)doc;
  (void)parent;
  (void)name;
  return false;
}

bool UndoManager::holds(const Doc& doc, const Item& item) const {
  (void)doc;
  (void)item;
  return false;
}

void UndoManager::keep(const Doc& doc, const Item& item) {
  (void)doc;
  (void)item;
}

}
