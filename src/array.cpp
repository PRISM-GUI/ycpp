// yjs/src/types/YArray.js and the array half of yjs/src/utils/YEvent.js
#include "ycpp/array.hpp"

#include "ycpp/content.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/map.hpp"
#include "ycpp/text.hpp"
#include "ycpp/utf8.hpp"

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
    out.items.insert(out.items.end(), any->values.begin(), any->values.end());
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
  if (std::holds_alternative<ContentType>(content)) {
    out.items.emplace_back(AnyMap{std::pmr::vector<std::pair<std::pmr::string, Any>>(memory)});
  }
}

}

ArrayRef Doc::array(std::string_view root_name) {
  if (!utf8::is_valid(root_name)) {
    return ArrayRef{};
  }
  container_root(root_name);
  return ArrayRef{this, std::nullopt, root_name};
}

bool ArrayRef::same_as(const ArrayRef& other) const {
  return doc_ == other.doc_ && parent_ == other.parent_ && name_ == other.name_;
}

std::size_t ArrayRef::length() const {
  return doc_ == nullptr ? 0 : doc_->sequence_length(parent_, name_);
}

std::optional<Any> ArrayRef::get(std::size_t index) const {
  return doc_ == nullptr ? std::nullopt : doc_->sequence_get(parent_, name_, index);
}

std::vector<Any> ArrayRef::slice(std::ptrdiff_t start, std::ptrdiff_t end) const {
  return doc_ == nullptr ? std::vector<Any>{} : doc_->sequence_slice(parent_, name_, start, end);
}

bool ArrayRef::insert(std::size_t index, std::span<const Any> values) {
  return doc_ != nullptr && doc_->sequence_insert(parent_, name_, index, values);
}

bool ArrayRef::push_back(const Any& value) {
  return insert(length(), std::span<const Any>(&value, 1));
}

bool ArrayRef::push_front(const Any& value) {
  return insert(0, std::span<const Any>(&value, 1));
}

bool ArrayRef::erase(std::size_t index, std::size_t length) {
  return doc_ != nullptr && doc_->sequence_erase(parent_, name_, index, length);
}

std::optional<ID> Doc::insert_type(Container& box, std::size_t index, std::uint32_t type_ref) {
  if (index > box.length) {
    return std::nullopt;
  }
  begin_local();
  if (index == 0) {
    update_marker_changes(box, 0, 1);
  }
  const std::optional<ID> reference =
      index == 0 ? std::nullopt : sequence_position(box, static_cast<std::uint32_t>(index));
  // The type item's id is the key its children are looked up under, so it is known before the
  // integration that would otherwise assign it.
  const ID id{client_id_, store_.state_of(client_id_)};
  std::uint32_t left_length = 0;
  std::optional<ID> right = box.start;
  if (reference.has_value()) {
    const Item* node = store_.item_at(*reference);
    right = node == nullptr ? std::nullopt : node->right;
    left_length = node == nullptr ? 0 : content_length(node->content);
  }
  Item item{};
  item.id = id;
  if (reference.has_value()) {
    item.origin = reference;
    if (const Item* node = store_.item_at(*reference); node != nullptr) {
      item.origin = ID{node->id.client, static_cast<std::uint32_t>(node->id.clock + left_length - 1)};
    }
  }
  item.right_origin = right;
  item.parent = box.parent.has_value() ? Parent{ParentItem{*box.parent}} : Parent{ParentKey{box.name}};
  item.content = Content{ContentType{type_ref, std::pmr::string(memory_)}};
  integrate(std::move(item));
  finish_local();
  return id;
}

MapRef ArrayRef::insert_map(std::size_t index) {
  const std::optional<ID> id = doc_ == nullptr
                                   ? std::nullopt
                                   : doc_->insert_type(doc_->sequence_container(parent_, name_), index,
                                                       map_ref);
  return id.has_value() ? MapRef{doc_, *id, {}} : MapRef{};
}

TextRef ArrayRef::insert_text(std::size_t index) {
  const std::optional<ID> id = doc_ == nullptr
                                   ? std::nullopt
                                   : doc_->insert_type(doc_->sequence_container(parent_, name_), index,
                                                       text_ref);
  return id.has_value() ? TextRef{doc_, *id, {}} : TextRef{};
}

ArrayRef ArrayRef::insert_array(std::size_t index) {
  const std::optional<ID> id = doc_ == nullptr
                                   ? std::nullopt
                                   : doc_->insert_type(doc_->sequence_container(parent_, name_), index,
                                                       array_ref);
  return id.has_value() ? ArrayRef{doc_, *id, {}} : ArrayRef{};
}

Connection ArrayRef::observe(ArrayObserver observer, void* context) {
  if (doc_ == nullptr) {
    return Connection{};
  }
  return Connection{doc_->lifetime_, doc_->add_array_observer(parent_, name_, observer, context)};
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
  std::optional<ID> cursor = box.start;
  while (cursor.has_value()) {
    const Item* item = doc.store_.item_at(*cursor);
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

}  // namespace ycpp
