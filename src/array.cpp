// yjs/src/types/YArray.js and the array half of yjs/src/utils/YEvent.js
#include "ycpp/array.hpp"

#include "ycpp/content.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/map.hpp"
#include "ycpp/text.hpp"
#include "ycpp/utf8.hpp"
#if YCPP_FEATURE_XML
#include "ycpp/xml.hpp"
#endif

#include <utility>

namespace ycpp {

namespace {

AnyMap map_with(std::pmr::memory_resource* memory) {
  return AnyMap{std::pmr::vector<std::pair<std::pmr::string, Any>>(memory)};
}

Any op_with(std::string_view kind, const Any& value, std::pmr::memory_resource* memory) {
  AnyMap op = map_with(memory);
  op.entries.emplace_back(std::pmr::string(kind, memory), value);
  return Any{std::move(op)};
}

// YArray's elements as YEvent reports them: a JSON or Any content contributes its values, a string
// one its text, and a nested type the empty map a handle would be created from.
void append_values(AnyArray& out, const Content& content, std::pmr::memory_resource* memory) {
  if (const auto* any = std::get_if<ContentAny>(&content)) {
    out.items.reserve(out.items.size() + any->size());
    for (std::size_t index = 0; index < any->size(); ++index) {
      out.items.push_back((*any)[index]);
    }
    return;
  }
  if (const auto* json = std::get_if<ContentJson>(&content)) {
    out.items.insert(out.items.end(), json->values.begin(), json->values.end());
    return;
  }
  if (const auto* string = std::get_if<ContentString>(&content)) {
    out.items.emplace_back(std::pmr::string(string->text, memory));
    return;
  }
  if (std::holds_alternative<ContentType>(content) ||
      std::holds_alternative<Boxed<ContentDoc>>(content)) {
    // A nested type or a subdocument is one element: the binding swaps this placeholder for the
    // live wrapper, so the delta keeps its positions.
    out.items.emplace_back(AnyMap{std::pmr::vector<std::pair<std::pmr::string, Any>>(memory)});
  }
}

}

ArrayRef Doc::array(std::string_view root_name) {
  if (!utf8::is_valid(root_name)) {
    return ArrayRef{};
  }
  container_root(root_name).type_ref = array_ref;
  return ArrayRef{lifetime_, std::nullopt, root_name};
}

ArrayRef Doc::array_handle(std::optional<ID> parent, std::string_view name) {
  if (!utf8::is_valid(name)) {
    return ArrayRef{};
  }
  if (parent.has_value()) {
    container_item(*parent);
  } else {
    container_root(name).type_ref = array_ref;
  }
  return ArrayRef{lifetime_, parent, name};
}

bool ArrayRef::same_as(const ArrayRef& other) const {
  return doc() == other.doc() && parent_ == other.parent_ && name_ == other.name_;
}

std::size_t ArrayRef::length() const {
  return doc() == nullptr ? 0 : doc()->sequence_length(parent_, name_);
}

std::optional<Any> ArrayRef::get(std::size_t index) const {
  return doc() == nullptr ? std::nullopt : doc()->sequence_get(parent_, name_, index);
}

std::vector<Any> ArrayRef::slice(std::ptrdiff_t start, std::ptrdiff_t end) const {
  return doc() == nullptr ? std::vector<Any>{} : doc()->sequence_slice(parent_, name_, start, end);
}

bool ArrayRef::insert(std::size_t index, std::span<const Any> values) {
  return doc() != nullptr && doc()->sequence_insert(parent_, name_, index, values);
}

bool ArrayRef::push_back(const Any& value) {
  return insert(length(), std::span<const Any>(&value, 1));
}

bool ArrayRef::push_front(const Any& value) {
  return insert(0, std::span<const Any>(&value, 1));
}

bool ArrayRef::erase(std::size_t index, std::size_t length) {
  return doc() != nullptr && doc()->sequence_erase(parent_, name_, index, length);
}

std::optional<ID> Doc::insert_type(Container& box, std::size_t index, std::uint32_t type_ref,
                                   std::string_view node_name) {
  return insert_content(box, index,
                        Content{ContentType{type_ref, std::pmr::string(node_name, memory_)}});
}

MapRef ArrayRef::insert_map(std::size_t index) {
  const std::optional<ID> id = doc() == nullptr
                                   ? std::nullopt
                                   : doc()->insert_type(doc()->sequence_container(parent_, name_), index,
                                                       map_ref);
  return id.has_value() ? MapRef{lifetime_, *id, {}} : MapRef{};
}

#if YCPP_FEATURE_TEXT
TextRef ArrayRef::insert_text(std::size_t index) {
  const std::optional<ID> id = doc() == nullptr
                                   ? std::nullopt
                                   : doc()->insert_type(doc()->sequence_container(parent_, name_), index,
                                                       text_ref);
  return id.has_value() ? TextRef{lifetime_, *id, {}} : TextRef{};
}
#else
TextRef ArrayRef::insert_text(std::size_t) {
  return TextRef{};
}
#endif

ArrayRef ArrayRef::insert_array(std::size_t index) {
  const std::optional<ID> id = doc() == nullptr
                                   ? std::nullopt
                                   : doc()->insert_type(doc()->sequence_container(parent_, name_), index,
                                                       array_ref);
  return id.has_value() ? ArrayRef{lifetime_, *id, {}} : ArrayRef{};
}

Connection ArrayRef::observe(ArrayObserver observer, void* context) {
  if (doc() == nullptr) {
    return Connection{};
  }
  return Connection{doc()->lifetime_, doc()->add_array_observer(parent_, name_, observer, context)};
}

#if YCPP_FEATURE_DEEP_OBSERVE
Connection ArrayRef::observe_deep(DeepObserver observer, void* context) {
  if (doc() == nullptr) {
    return Connection{};
  }
  return Connection{doc()->lifetime_, doc()->add_deep_observer(parent_, name_, observer, context)};
}
#endif

std::optional<RelativePosition> ArrayRef::sticky_index(std::size_t index,
                                                       std::int32_t assoc) const {
  return doc() == nullptr ? std::nullopt : doc()->relative_position(parent_, name_, index, assoc);
}

// YEvent.changes for a YArray: a deleted item this transaction removed counts as a delete, an item
// from this transaction as an insert, and everything else as a retain. A trailing retain is left
// out because it says nothing about what changed.
std::vector<Any> ArrayRef::delta(Doc& doc, const Doc::Container& box, const StateVector& before,
                                 const DeleteSet& deletes) {
  std::pmr::memory_resource* memory = doc.memory_;
  std::vector<Any> ops;
  AnyArray inserted = AnyArray{std::pmr::vector<Any>(memory)};
  std::uint32_t delete_len = 0;
  std::uint32_t retain = 0;
  int action = 0;
  bool ended = false;
  const auto flush = [&]() {
    if (action == 1 && !inserted.items.empty()) {
      ops.push_back(op_with("insert", Any{std::move(inserted)}, memory));
      inserted = AnyArray{std::pmr::vector<Any>(memory)};
    } else if (action == 2 && delete_len > 0) {
      ops.push_back(op_with("delete", Any{static_cast<std::int64_t>(delete_len)}, memory));
    } else if (action == 3 && retain > 0 && !ended) {
      // YEvent.changes leaves a trailing retain out: it says nothing about what changed.
      ops.push_back(op_with("retain", Any{static_cast<std::int64_t>(retain)}, memory));
    }
    action = 0;
    delete_len = 0;
    retain = 0;
  };
  Slot cursor = box.start;
  while (cursor != no_slot) {
    const Item* item = doc.store_.item_at_slot(cursor);
    if (item == nullptr) {
      break;
    }
    const bool added = item->id.clock >= before.get(item->id.client);
    if (item->deleted) {
      if (deletes.contains(ID{item->id.client, item->id.clock}) && !added) {
        if (action != 2) {
          flush();
          action = 2;
        }
        delete_len += content_length(item->content);
      }
    } else if (added) {
      if (action != 1) {
        flush();
        action = 1;
      }
      append_values(inserted, item->content, memory);
    } else {
      if (action != 3) {
        flush();
        action = 3;
      }
      retain += content_length(item->content);
    }
    cursor = item->right;
  }
  ended = true;
  flush();
  return ops;
}

std::string ArrayRef::to_json() const {
  // Doc::to_json serialises a root as a map, so the array is written here from its elements.
  std::string out = "[";
  const std::size_t count = length();
  for (std::size_t index = 0; index < count; ++index) {
    if (index != 0) {
      out.push_back(',');
    }
    const std::optional<Any> value = get(index);
    out += value.has_value() ? ycpp::to_json(*value) : "null";
  }
  out.push_back(']');
  return out;
}

MapRef ArrayRef::child_map(std::size_t index) const {
  if (doc() == nullptr) {
    return MapRef{};
  }
  const auto element = doc()->sequence_element(parent_, name_, index);
  const Item* item = element.has_value() ? nested_type(element->item, map_ref) : nullptr;
  return item == nullptr ? MapRef{} : MapRef{lifetime_, item->id, {}};
}

#if YCPP_FEATURE_TEXT
TextRef ArrayRef::child_text(std::size_t index) const {
  if (doc() == nullptr) {
    return TextRef{};
  }
  const auto element = doc()->sequence_element(parent_, name_, index);
  const Item* item = element.has_value() ? nested_type(element->item, text_ref) : nullptr;
  return item == nullptr ? TextRef{} : TextRef{lifetime_, item->id, {}};
}
#else
TextRef ArrayRef::child_text(std::size_t) const {
  return TextRef{};
}
#endif

ArrayRef ArrayRef::child_array(std::size_t index) const {
  if (doc() == nullptr) {
    return ArrayRef{};
  }
  const auto element = doc()->sequence_element(parent_, name_, index);
  const Item* item = element.has_value() ? nested_type(element->item, array_ref) : nullptr;
  return item == nullptr ? ArrayRef{} : ArrayRef{lifetime_, item->id, {}};
}

#if YCPP_FEATURE_XML
XmlFragmentRef ArrayRef::insert_xml_fragment(std::size_t index) {
  const std::optional<ID> id =
      doc() == nullptr
          ? std::nullopt
          : doc()->insert_type(doc()->sequence_container(parent_, name_), index,
                               xml_fragment_ref);
  return id.has_value() ? XmlFragmentRef{lifetime_, *id, {}} : XmlFragmentRef{};
}

XmlFragmentRef ArrayRef::child_xml_fragment(std::size_t index) const {
  if (doc() == nullptr) {
    return XmlFragmentRef{};
  }
  const auto element = doc()->sequence_element(parent_, name_, index);
  const Item* item =
      element.has_value() ? nested_type(element->item, xml_fragment_ref) : nullptr;
  return item == nullptr ? XmlFragmentRef{} : XmlFragmentRef{lifetime_, item->id, {}};
}
#endif

void Doc::dispatch_array_changes(const TransactionState& state) {
  for (const ListChange& change : state.changed_lists) {
    // Transaction.js skips a type whose item this transaction deleted.
    if (change.parent.has_value()) {
      const Item* item = store_.item_at(*change.parent);
      if (item == nullptr || item->deleted) {
        continue;
      }
    }
    const Container* box = change.parent.has_value() ? find_container(change.parent, {})
                                                     : find_root(change.name);
    if (box == nullptr) {
      continue;
    }
    const std::vector<Any> delta = ArrayRef::delta(*this, *box, state.before, state.deletes);
    std::vector<ArrayObserverEntry> handlers;
    for (const ArrayObserverEntry& entry : array_observers_) {
      if (entry.parent == change.parent && entry.name == change.name && entry.handler != nullptr) {
        handlers.push_back(entry);
      }
    }
    // Holding the control block keeps it valid if a callback destroys the document.
    const std::shared_ptr<DocLifetime> lifetime = lifetime_;
    for (const ArrayObserverEntry& handler : handlers) {
      if (!observer_registered(handler.id)) {
        continue;
      }
      handler.handler(handler.context, delta);
      if (lifetime->doc == nullptr) {
        return;
      }
    }
  }
}

// YArray.toJSON: the visible elements in order, each read as item_any does.
Any Doc::array_any(std::optional<ID> parent, std::string_view name, std::uint32_t depth) const {
  AnyArray items{std::pmr::vector<Any>(memory_)};
  const Container* box = parent.has_value() ? find_container(parent, {}) : find_root(name);
  Slot cursor = box == nullptr ? no_slot : box->start;
  while (cursor != no_slot) {
    const Item* item = store_.item_at_slot(cursor);
    if (item == nullptr) {
      break;
    }
    if (!item->deleted) {
      // A type is one element; any other content may hold several.
      const bool nested = content_kind(item->content) == ContentKind::type;
      const std::uint32_t length = content_length(item->content);
      for (std::uint32_t offset = 0; offset < (nested ? 1u : length); ++offset) {
        std::optional<Any> value = nested ? item_any(*item, depth)
                                          : content_element(item->content, offset);
        if (value.has_value()) {
          items.items.push_back(std::move(*value));
        }
      }
    }
    cursor = item->right;
  }
  return Any{std::move(items)};
}

}  // namespace ycpp
