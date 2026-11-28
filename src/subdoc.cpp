// yjs/src/structs/ContentDoc.js and the subdocument half of yjs/src/utils/Doc.js and Transaction.js.
#include "ycpp/doc.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/array.hpp"
#include "ycpp/content.hpp"
#include "ycpp/id.hpp"
#include "ycpp/item.hpp"
#include "ycpp/map.hpp"
#include "ycpp/store.hpp"
#include "ycpp/utf8.hpp"

namespace ycpp {

namespace {

// ContentDoc.opts: Yjs writes only the options that differ from a fresh document, in this order.
Any subdoc_options(const Doc& doc, std::pmr::memory_resource* memory) {
  AnyMap options{std::pmr::vector<std::pair<std::pmr::string, Any>>(memory)};
  if (!doc.gc()) {
    options.entries.emplace_back("gc", Any{false});
  }
  if (doc.auto_load()) {
    options.entries.emplace_back("autoLoad", Any{true});
  }
  return Any{std::move(options)};
}

ContentDoc subdoc_content(const Doc& doc, std::shared_ptr<Doc> handle, std::pmr::memory_resource* memory) {
  return ContentDoc{std::pmr::string(doc.guid(), memory), subdoc_options(doc, memory),
                    std::move(handle)};
}

}

void Doc::set_guid(std::string_view guid) { guid_.assign(guid.begin(), guid.end()); }

void Doc::load() {
  if (!parent_item_.has_value() || should_load_) {
    should_load_ = true;
    return;
  }
  should_load_ = true;
  const std::shared_ptr<DocLifetime> lifetime = parent_lifetime_.lock();
  if (!lifetime || lifetime->doc == nullptr) {
    return;
  }
  Doc& parent = *lifetime->doc;
  const std::shared_ptr<Doc> handle = parent.subdoc_at(*parent_item_);
  if (handle.get() != this) {
    return;
  }
  parent.begin_local();
  parent.note_subdoc_loaded(handle);
  parent.finish_local();
}

void Doc::destroy() {
  if (destroyed_) {
    return;
  }
  destroyed_ = true;
  const std::vector<std::shared_ptr<Doc>> children = get_subdocs();
  for (const std::shared_ptr<Doc>& child : children) {
    if (child != nullptr) {
      child->destroy();
    }
  }
  if (!parent_item_.has_value()) {
    return;
  }
  const ID item = *parent_item_;
  parent_item_.reset();
  const std::shared_ptr<DocLifetime> lifetime = parent_lifetime_.lock();
  parent_lifetime_.reset();
  if (!lifetime || lifetime->doc == nullptr) {
    return;
  }
  Doc& parent = *lifetime->doc;
  parent.begin_local();
  parent.detach_subdoc(item, this);
  parent.finish_local();
}

std::vector<std::shared_ptr<Doc>> Doc::get_subdocs() const {
  return std::vector<std::shared_ptr<Doc>>(subdocs_.begin(), subdocs_.end());
}

bool Doc::is_ancestor_of(const Doc& other) const {
  const Doc* current = &other;
  for (;;) {
    if (current == this) {
      return true;
    }
    const std::shared_ptr<DocLifetime> lifetime = current->parent_lifetime_.lock();
    if (!lifetime || lifetime->doc == nullptr) {
      return false;
    }
    current = lifetime->doc;
  }
}

std::uint64_t Doc::next_subdoc_client_id() {
  // The id only has to survive until the parent adopts the document, so mixing this document's own
  // id with a counter is enough: two subdocuments read by one peer differ, and two peers reading the
  // same update differ as long as their ids do. 53 bits keep it inside a JS number.
  const std::uint64_t mixed = client_id_ * 0x9E3779B97F4A7C15ull + (++subdoc_serial_);
  const std::uint64_t id = mixed & ((std::uint64_t{1} << 53) - 1);
  return id == 0 ? 1 : id;
}

bool Doc::subdoc_parent_gone(const Doc& subdoc) const {
  if (!subdoc.parent_item_.has_value()) {
    return false;
  }
  const Item* item = store_.item_at(*subdoc.parent_item_);
  return item == nullptr || item->deleted;
}

std::vector<std::string> Doc::get_subdoc_guids() const {
  std::vector<std::string> guids;
  for (const std::shared_ptr<Doc>& subdoc : subdocs_) {
    const std::string guid(subdoc->guid());
    if (std::find(guids.begin(), guids.end(), guid) == guids.end()) {
      guids.push_back(guid);
    }
  }
  return guids;
}

Connection Doc::observe_subdocs(SubdocsObserver observer, void* context) {
  return Connection{lifetime_, add_subdocs_observer(observer, context)};
}

std::uint64_t Doc::add_subdocs_observer(SubdocsObserver observer, void* context) {
  subdocs_observers_.push_back(SubdocsObserverEntry{++last_observer_, observer, context});
  return last_observer_;
}

void Doc::note_subdoc_added(const std::shared_ptr<Doc>& doc) {
  current_state().subdocs_added.push_back(doc);
}

void Doc::note_subdoc_removed(const std::shared_ptr<Doc>& doc) {
  current_state().subdocs_removed.push_back(doc);
}

void Doc::note_subdoc_loaded(const std::shared_ptr<Doc>& doc) {
  current_state().subdocs_loaded.push_back(doc);
}

std::shared_ptr<Doc> Doc::subdoc_at(ID id) const {
  const Item* item = store_.item_at(id);
  if (item == nullptr) {
    return nullptr;
  }
  const ContentDoc* content = as_doc(item->content);
  return content == nullptr ? nullptr : content->doc;
}

void Doc::detach_subdoc(ID id, const Doc* self) {
  Item* item = store_.item_at(id);
  if (item == nullptr) {
    return;
  }
  auto* content = const_cast<ContentDoc*>(as_doc(item->content));
  if (content == nullptr) {
    return;
  }
  const std::shared_ptr<Doc> previous = content->doc;
  auto replacement = std::make_shared<Doc>(client_id_, gc_, memory_);
  const std::string_view guid =
      previous != nullptr ? previous->guid() : std::string_view(guid_);
  replacement->guid_.assign(guid.begin(), guid.end());
  replacement->should_load_ = false;
  replacement->auto_load_ = previous != nullptr ? previous->auto_load_ : auto_load_;
  replacement->parent_item_ = id;
  replacement->parent_lifetime_ = lifetime_;
  content->doc = replacement;
  if (!item->deleted) {
    note_subdoc_added(replacement);
  }
  if (previous.get() == self && !item->deleted) {
    note_subdoc_removed(previous);
  }
}

void Doc::dispatch_subdocs(TransactionState& state) {
  // Yjs ContentDoc.delete: a subdoc deleted in the transaction that added it never reports "added".
  for (auto added = state.subdocs_added.begin(); added != state.subdocs_added.end();) {
    if (*added == nullptr || subdoc_parent_gone(**added)) {
      added = state.subdocs_added.erase(added);
    } else {
      ++added;
    }
  }
  // Deleted entries leave the set the same way destroy() does, but they never ran through it.
  for (const std::shared_ptr<Doc>& subdoc : subdocs_) {
    if (!subdoc_parent_gone(*subdoc)) {
      continue;
    }
    const auto added = std::find(state.subdocs_added.begin(), state.subdocs_added.end(), subdoc);
    if (added != state.subdocs_added.end()) {
      state.subdocs_added.erase(added);
      continue;
    }
    if (std::find(state.subdocs_removed.begin(), state.subdocs_removed.end(), subdoc) ==
        state.subdocs_removed.end()) {
      state.subdocs_removed.push_back(subdoc);
    }
  }
  if (state.subdocs_added.empty() && state.subdocs_removed.empty() &&
      state.subdocs_loaded.empty()) {
    return;
  }
  for (const std::shared_ptr<Doc>& subdoc : state.subdocs_added) {
    if (subdoc == nullptr) {
      continue;
    }
    // Yjs cleanupTransactions: a subdocument takes its parent's client id, so both documents write
    // under the same name, as they do in a Yjs room.
    if (subdoc->store_.slot_count() == 0) {
      subdoc->client_id_ = client_id_;
    }
    // simplify: a subdocument that already holds structs keeps its own client id, because a ycpp
    // store is keyed by the id its items were created with; Yjs rewrites clientID even then. Add
    // re-keying of an existing store when a peer's subdoc arrives with structs under ours.
    if (std::find(subdocs_.begin(), subdocs_.end(), subdoc) == subdocs_.end()) {
      subdocs_.push_back(subdoc);
    }
  }
  for (const std::shared_ptr<Doc>& subdoc : state.subdocs_removed) {
    const auto found = std::find(subdocs_.begin(), subdocs_.end(), subdoc);
    if (found != subdocs_.end()) {
      subdocs_.erase(found);
    }
  }
  if (!subdocs_observers_.empty()) {
    // Same snapshot rule as the other dispatches: an observer may unobserve or destroy the document.
    const std::pmr::vector<SubdocsObserverEntry> snapshot(subdocs_observers_.begin(),
                                                         subdocs_observers_.end(), memory_);
    const std::shared_ptr<DocLifetime> guard = lifetime_;
    for (const SubdocsObserverEntry& observer : snapshot) {
      if (observer.handler == nullptr || !observer_registered(observer.id)) {
        continue;
      }
      const SubdocsEvent event{state.subdocs_added, state.subdocs_removed, state.subdocs_loaded};
      observer.handler(observer.context, event);
      if (guard->doc == nullptr) {
        return;
      }
    }
  }
  // Yjs cleanupTransactions destroys every removed subdoc, cascading into its own subtree; the
  // entry in its parent item then holds a fresh, empty handle (detach_subdoc builds it).
  const std::vector<std::shared_ptr<Doc>> removed(state.subdocs_removed.begin(),
                                                  state.subdocs_removed.end());
  for (const std::shared_ptr<Doc>& subdoc : removed) {
    if (subdoc != nullptr) {
      subdoc->destroy();
    }
  }
}

bool MapRef::set_doc(std::string_view key, const std::shared_ptr<Doc>& doc) {
  Doc* owner = this->doc();
  if (owner == nullptr || doc == nullptr || doc->parent_item().has_value() ||
      doc->is_ancestor_of(*owner)) {
    return false;
  }
  if (!utf8::is_valid(key)) {
    return false;
  }
  return owner->local_set(parent_, name_, key,
                          Content{Boxed<ContentDoc>(subdoc_content(*doc, doc, owner->memory()),
                                                    owner->memory())});
}

std::shared_ptr<Doc> MapRef::child_doc(std::string_view key) const {
  const Item* item = value_item(key);
  if (item == nullptr) {
    return nullptr;
  }
  const ContentDoc* content = as_doc(item->content);
  return content == nullptr ? nullptr : content->doc;
}

bool ArrayRef::insert_doc(std::size_t index, const std::shared_ptr<Doc>& doc) {
  Doc* owner = this->doc();
  if (owner == nullptr || doc == nullptr || doc->parent_item().has_value() ||
      doc->is_ancestor_of(*owner)) {
    return false;
  }
  Doc::Container& box = owner->sequence_container(parent_, name_);
  return owner
      ->insert_content(box, index,
                       Content{Boxed<ContentDoc>(subdoc_content(*doc, doc, owner->memory()),
                                                 owner->memory())})
      .has_value();
}

std::shared_ptr<Doc> ArrayRef::child_doc(std::size_t index) const {
  Doc* owner = this->doc();
  if (owner == nullptr) {
    return nullptr;
  }
  const std::optional<Doc::SequenceElement> element =
      owner->sequence_element(parent_, name_, index);
  if (!element.has_value()) {
    return nullptr;
  }
  const ContentDoc* content = as_doc(element->item->content);
  return content == nullptr ? nullptr : content->doc;
}

}
