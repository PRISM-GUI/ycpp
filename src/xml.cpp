// yjs/src/types/YXml{Fragment,Element,Text,Hook}.js and yjs/src/utils/YXmlEvent.js
#include "ycpp/xml.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ycpp/content.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/id.hpp"
#include "ycpp/utf8.hpp"
#if YCPP_FEATURE_ARRAY
#include "ycpp/array.hpp"
#endif

namespace ycpp {

namespace {

XmlKind kind_of_ref(std::uint32_t type_ref) {
  switch (type_ref) {
    case xml_element_ref:
      return XmlKind::element;
    case xml_text_ref:
      return XmlKind::text;
    case xml_hook_ref:
      return XmlKind::hook;
    default:
      return XmlKind::fragment;
  }
}

// A node's identity inside its document: where its parent item is, its name, and its kind.
std::string node_key(const std::optional<ID>& parent, std::string_view name, XmlKind kind) {
  std::string key;
  if (parent.has_value()) {
    key.append(std::to_string(parent->client));
    key.push_back(':');
    key.append(std::to_string(parent->clock));
  }
  key.push_back('\x1f');
  key.append(name);
  key.push_back('\x1f');
  key.push_back(static_cast<char>('0' + static_cast<int>(kind)));
  return key;
}

// Yjs renders an attribute value by interpolating it into a template literal, which is JavaScript's
// String(): a string as it is, a number or boolean in JavaScript's own form, an object as
// "[object Object]", and an array as its elements joined by commas.
std::string js_number(double value) {
  char buffer[40];
  const std::to_chars_result result =
      std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::general);
  if (result.ec != std::errc()) {
    return {};
  }
  return std::string(buffer, result.ptr);
}

std::string js_string(const Any& value) {
  switch (value.kind()) {
    case AnyKind::string:
      return std::string(value.as_string());
    case AnyKind::null:
      return "null";
    case AnyKind::undefined:
      return "undefined";
    case AnyKind::boolean:
      return value.as_bool() ? "true" : "false";
    case AnyKind::integer:
      return std::to_string(value.as_integer());
    case AnyKind::big_int:
      return std::to_string(value.as_big_int());
    case AnyKind::real:
      return js_number(value.as_real());
    case AnyKind::binary: {
      std::string text;
      for (const byte element : value.as_binary()) {
        if (!text.empty()) {
          text.push_back(',');
        }
        text.append(std::to_string(static_cast<std::uint32_t>(element)));
      }
      return text;
    }
    case AnyKind::array: {
      std::string text;
      for (const Any& element : value.as_array().items) {
        if (!text.empty()) {
          text.push_back(',');
        }
        // Array.prototype.toString renders a hole or a null element as nothing at all.
        if (element.kind() != AnyKind::null && element.kind() != AnyKind::undefined) {
          text.append(js_string(element));
        }
      }
      return text;
    }
    case AnyKind::map:
      return "[object Object]";
  }
  return {};
}

// toLocaleLowerCase for the scripts a document name or attribute realistically carries. The rest of
// Unicode is left as it is.
// simplify: full Unicode case folding needs a generated table; add one if a document ever needs it.
void lower_utf8(std::string& text, std::size_t& index) {
  const auto first = static_cast<std::uint8_t>(text[index]);
  std::size_t length = 1;
  std::uint32_t code = first;
  if (first >= 0xf0) {
    length = 4;
    code = first & 0x07;
  } else if (first >= 0xe0) {
    length = 3;
    code = first & 0x0f;
  } else if (first >= 0xc0) {
    length = 2;
    code = first & 0x1f;
  } else {
    text[index] = static_cast<char>(std::tolower(first));
    ++index;
    return;
  }
  if (index + length > text.size()) {
    ++index;
    return;
  }
  for (std::size_t offset = 1; offset < length; ++offset) {
    code = (code << 6) | (static_cast<std::uint8_t>(text[index + offset]) & 0x3f);
  }
  // The offsets below are UnicodeData.txt's simple lowercase mappings for the scripts a document
  // name or attribute carries, as ranges of constant delta. Latin Extended-B's scattered pairs and
  // the rest of Unicode are left alone.
  // simplify: full Unicode case folding needs a generated table; add one if a document needs it.
  static constexpr struct {
    std::uint32_t first;
    std::uint32_t last;
    std::int32_t delta;
  } ranges[] = {
      {0x00c0, 0x00d6, 32},   {0x00d8, 0x00de, 32},   {0x0100, 0x0136, 1},
      {0x0139, 0x0147, 1},    {0x014a, 0x0176, 1},    {0x0178, 0x0178, -121},
      {0x0179, 0x017d, 1},    {0x0386, 0x0386, 38},   {0x0388, 0x038a, 37},
      {0x038c, 0x038c, 64},   {0x038e, 0x038f, 63},   {0x0391, 0x03a1, 32},
      {0x03a3, 0x03ab, 32},   {0x0400, 0x040f, 80},   {0x0410, 0x042f, 32},
      {0x0460, 0x0480, 1},    {0x048a, 0x04be, 1},    {0x04c0, 0x04c0, 15},
      {0x04c1, 0x04cd, 1},    {0x04d0, 0x04f8, 1},    {0x0531, 0x0556, 48},
      {0x10a0, 0x10c5, 7264},
  };
  for (const auto& range : ranges) {
    if (code >= range.first && code <= range.last) {
      code = static_cast<std::uint32_t>(static_cast<std::int32_t>(code) + range.delta);
      break;
    }
  }
  const std::size_t encoded = code < 0x80 ? 1 : code < 0x800 ? 2 : 3;
  if (encoded != length) {
    index += length;
    return;
  }
  std::size_t out = index;
  if (code < 0x80) {
    text[out++] = static_cast<char>(code);
  } else if (code < 0x800) {
    text[out++] = static_cast<char>(0xc0 | (code >> 6));
    text[out++] = static_cast<char>(0x80 | (code & 0x3f));
  } else {
    text[out++] = static_cast<char>(0xe0 | (code >> 12));
    text[out++] = static_cast<char>(0x80 | ((code >> 6) & 0x3f));
    text[out++] = static_cast<char>(0x80 | (code & 0x3f));
  }
  index += length;
}

std::string lower_text(std::string_view text) {
  std::string lowered(text);
  std::size_t index = 0;
  while (index < lowered.size()) {
    lower_utf8(lowered, index);
  }
  return lowered;
}

struct NamedAttribute {
  std::string name;
  std::string value;
};

std::string open_tag(std::string_view name, std::vector<NamedAttribute> attributes) {
  std::sort(attributes.begin(), attributes.end(),
            [](const NamedAttribute& left, const NamedAttribute& right) {
              return left.name < right.name;
            });
  std::string tag = "<";
  tag.append(name);
  for (const NamedAttribute& attribute : attributes) {
    tag.append(" ");
    tag.append(attribute.name);
    tag.append("=\"");
    tag.append(attribute.value);
    tag.append("\"");
  }
  tag.append(">");
  return tag;
}

// YXmlText.toString: every delta run carries a map from node name to that node's attributes.
// A node whose value is not an object still renders, with no attributes.
std::vector<std::pair<std::string, const AnyMap*>> nested_nodes(const AnyMap& attributes) {
  std::vector<std::pair<std::string, const AnyMap*>> nodes;
  for (const auto& [name, value] : attributes.entries) {
    nodes.emplace_back(name, value.kind() == AnyKind::map ? &value.as_map() : nullptr);
  }
  std::sort(nodes.begin(), nodes.end(),
            [](const auto& left, const auto& right) { return left.first < right.first; });
  return nodes;
}

std::string render_run(const std::string& insert, const AnyMap& attributes) {
  const std::vector<std::pair<std::string, const AnyMap*>> nodes = nested_nodes(attributes);
  std::string out;
  for (const auto& [name, node_attributes] : nodes) {
    std::vector<NamedAttribute> sorted;
    if (node_attributes != nullptr) {
      for (const auto& [key, value] : node_attributes->entries) {
        sorted.push_back(NamedAttribute{std::string(key), js_string(value)});
      }
    }
    out.append(open_tag(name, std::move(sorted)));
  }
  out.append(insert);
  for (auto node = nodes.rbegin(); node != nodes.rend(); ++node) {
    out.append("</");
    out.append(node->first);
    out.append(">");
  }
  return out;
}

std::string render_text(const std::vector<Any>& delta) {
  std::string out;
  for (const Any& operation : delta) {
    if (operation.kind() != AnyKind::map) {
      continue;
    }
    std::string insert;
    const AnyMap* attributes = nullptr;
    for (const auto& [key, value] : operation.as_map().entries) {
      if (key == "insert") {
        insert = js_string(value);
      } else if (key == "attributes" && value.kind() == AnyKind::map) {
        attributes = &value.as_map();
      }
    }
    out.append(attributes == nullptr ? insert : render_run(insert, *attributes));
  }
  return out;
}

void collect_attribute(void* raw, std::string_view key, const Any& value) {
  auto* attributes = static_cast<std::vector<std::pair<std::string, Any>>*>(raw);
  attributes->emplace_back(key, value);
}

}

std::uint64_t Doc::add_xml_observer(std::optional<ID> parent, std::string_view name,
                                    XmlObserver handler, void* context) {
  xml_observers_.push_back(XmlObserverEntry{++last_observer_, parent,
                                            std::pmr::string(name, memory_), handler, context});
  return last_observer_;
}

std::uint32_t Doc::xml_kind_of(ID item) const {
  const Item* value = store_.item_at(item);
  if (value == nullptr) {
    return xml_fragment_ref;
  }
  if (const auto* type = std::get_if<ContentType>(&value->content)) {
    return type->type_ref;
  }
  return xml_fragment_ref;
}

std::string Doc::xml_name(ID item) const {
  const Item* value = store_.item_at(item);
  if (value == nullptr) {
    return {};
  }
  if (const auto* type = std::get_if<ContentType>(&value->content)) {
    return std::string(type->node_name);
  }
  return {};
}

std::optional<Doc::XmlSpot> Doc::xml_spot(ID item) const {
  const Item* value = store_.item_at(item);
  if (value == nullptr) {
    return std::nullopt;
  }
  if (const auto* parent = std::get_if<ParentItem>(&value->parent)) {
    return XmlSpot{parent->id, std::pmr::string(memory_)};
  }
  if (const auto* key = std::get_if<ParentKey>(&value->parent)) {
    return XmlSpot{std::nullopt, std::pmr::string(key->key, memory_)};
  }
  return std::nullopt;
}

std::optional<ID> Doc::xml_child(std::optional<ID> parent, std::string_view name,
                                 std::size_t index) const {
  const std::optional<SequenceElement> element = sequence_element(parent, name, index);
  if (!element.has_value()) {
    return std::nullopt;
  }
  if (!std::holds_alternative<ContentType>(element->item->content)) {
    return std::nullopt;
  }
  return element->item->id;
}

std::optional<std::size_t> Doc::xml_index(ID item) const {
  const Item* target = store_.item_at(item);
  if (target == nullptr) {
    return std::nullopt;
  }
  std::optional<ID> parent;
  std::string_view name;
  if (const auto* item_parent = std::get_if<ParentItem>(&target->parent)) {
    parent = item_parent->id;
  } else if (const auto* key_parent = std::get_if<ParentKey>(&target->parent)) {
    name = key_parent->key;
  } else {
    return std::nullopt;
  }
  const Container* box = parent.has_value() ? find_container(parent, {}) : find_root(name);
  if (box == nullptr) {
    return std::nullopt;
  }
  std::size_t index = 0;
  for (Slot cursor = box->start; cursor != no_slot;) {
    const Item* current = store_.item_at_slot(cursor);
    if (current == nullptr) {
      break;
    }
    if (current->id == item) {
      return index;
    }
    if (!current->deleted && content_countable(current->content)) {
      index += content_length(current->content);
    }
    cursor = current->right;
  }
  return std::nullopt;
}

std::optional<ID> Doc::xml_insert(std::optional<ID> parent, std::string_view name,
                                  std::size_t index, std::uint32_t type_ref,
                                  std::string_view node_name) {
  if (!utf8::is_valid(node_name)) {
    return std::nullopt;
  }
  Container& box = parent.has_value() ? container_item(*parent) : container_root(name);
  // Yjs's typeListInsertGenerics appends when the index is past the end, while the list primitive
  // rejects it: an xml insert at or past the length is a push.
  const std::size_t position = index > box.length ? static_cast<std::size_t>(box.length) : index;
  return insert_type(box, position, type_ref, node_name);
}

std::string Doc::xml_node_render(ID item, std::uint32_t depth) const {
  const Item* value = store_.item_at(item);
  if (value == nullptr || value->deleted) {
    return {};
  }
  const auto* type = std::get_if<ContentType>(&value->content);
  if (type == nullptr) {
    return {};
  }
  return xml_render(item, {}, type->type_ref, depth);
}

std::string Doc::xml_children(const Container* box, std::uint32_t depth) const {
  std::string out;
  for (Slot cursor = box == nullptr ? no_slot : box->start; cursor != no_slot;) {
    const Item* item = store_.item_at_slot(cursor);
    if (item == nullptr) {
      break;
    }
    if (!item->deleted) {
      out.append(xml_node_render(item->id, depth + 1));
    }
    cursor = item->right;
  }
  return out;
}

std::string Doc::xml_render(std::optional<ID> parent, std::string_view name,
                            std::uint32_t type_ref, std::uint32_t depth) const {
  if (depth > max_any_depth) {
    // A decoded document can nest deeper than the Any reader accepts; rendering stops there rather
    // than recursing without bound.
    return {};
  }
  if (type_ref == xml_text_ref || type_ref == text_ref) {
    return render_text(TextRef{lifetime_, parent, name}.to_delta());
  }
  if (type_ref == xml_hook_ref) {
    return "[object Object]";
  }
  const Container* box = parent.has_value() ? find_container(parent, {}) : find_root(name);
  if (type_ref != xml_element_ref) {
    return box == nullptr ? std::string() : xml_children(box, depth);
  }
  // An element whose children container does not exist yet still has its tag and attributes:
  // container_item() creates the container lazily, only the first child needs it.
  const std::string node_name = parent.has_value() ? lower_text(xml_name(*parent)) : std::string();
  std::vector<NamedAttribute> attributes;
  if (box != nullptr) {
    for (const KeyIndex::Entry& entry : box->keys.entries()) {
      const Item* item = store_.item_at(entry.id);
      if (item == nullptr || item->deleted) {
        continue;
      }
      const std::optional<Any> value = item_any(*item, depth + 1);
      attributes.push_back(NamedAttribute{std::string(keys_.text(entry.key_slot)),
                                          value.has_value() ? js_string(*value) : std::string()});
    }
  }
  std::string out = open_tag(node_name, std::move(attributes));
  if (box != nullptr) {
    out.append(xml_children(box, depth));
  }
  out.append("</");
  out.append(node_name);
  out.append(">");
  return out;
}

void Doc::dispatch_xml_changes(const TransactionState& state) {
  if (xml_observers_.empty()) {
    return;
  }
  const std::pmr::vector<XmlObserverEntry> snapshot(xml_observers_.begin(), xml_observers_.end(),
                                                    memory_);
  const std::shared_ptr<DocLifetime> lifetime = lifetime_;
  for (const TypeRef& type : state.changed_types) {
    if (type.parent.has_value()) {
      const Item* item = store_.item_at(*type.parent);
      if (item == nullptr || item->deleted) {
        continue;
      }
    }
    bool children_changed = false;
    for (const ListChange& change : state.changed_lists) {
      if (change.parent == type.parent && (type.parent.has_value() || change.name == type.name)) {
        children_changed = true;
        break;
      }
    }
    std::vector<XmlObserverEntry> handlers;
    for (const XmlObserverEntry& observer : snapshot) {
      if (observer.handler == nullptr || observer.parent != type.parent ||
          (!type.parent.has_value() && observer.name != type.name)) {
        continue;
      }
      handlers.push_back(observer);
    }
    if (handlers.empty()) {
      continue;
    }
    XmlEvent event(memory_);
    event.child_list_changed = children_changed;
    if (children_changed) {
      const Container* box =
          type.parent.has_value() ? find_container(type.parent, {}) : find_root(type.name);
      if (box != nullptr) {
        // YXmlFragment extends YArray, so an element or a fragment reports the list delta and only a
        // text reports the text delta.
        const std::uint32_t known_ref =
            type.parent.has_value() ? xml_kind_of(*type.parent) : box->type_ref;
        std::vector<Any> delta;
        if (known_ref == xml_text_ref || known_ref == text_ref) {
          delta = TextRef::delta(*this, *box, state.before, state.deletes);
        } else {
#if YCPP_FEATURE_ARRAY
          delta = ArrayRef::delta(*this, *box, state.before, state.deletes);
#else
          // A build without the array feature has no list delta at all; the text shape is the closest
          // this configuration can do, and ycpp's own wheels always compile both.
          delta = TextRef::delta(*this, *box, state.before, state.deletes);
#endif
        }
        event.delta.assign(delta.begin(), delta.end());
      }
    }
    for (const KeyChange& change : state.changed_keys) {
      if (change.parent == type.parent &&
          (type.parent.has_value() || change.name == type.name)) {
        event.attributes_changed.emplace_back(change.key.begin(), change.key.end());
      }
    }
    event.keys = map_changes(state, type.parent, type.name);
    for (const XmlObserverEntry& handler : handlers) {
      if (!observer_registered(handler.id)) {
        continue;
      }
      handler.handler(handler.context, event);
      if (lifetime->doc == nullptr) {
        return;
      }
    }
  }
}

XmlFragmentRef Doc::xml_fragment(std::string_view root_name) {
  if (!utf8::is_valid(root_name)) {
    return {};
  }
  container_root(root_name).type_ref = xml_fragment_ref;
  return XmlFragmentRef{lifetime_, std::nullopt, root_name};
}

XmlFragmentRef Doc::xml_fragment_handle(std::optional<ID> parent, std::string_view name) {
  if (parent.has_value()) {
    container_item(*parent);
  }
  return XmlFragmentRef{lifetime_, parent, name};
}

XmlElementRef Doc::xml_element_handle(std::optional<ID> parent, std::string_view name) {
  if (parent.has_value()) {
    container_item(*parent);
  }
  return XmlElementRef{lifetime_, parent, name};
}

XmlTextRef Doc::xml_text_handle(std::optional<ID> parent, std::string_view name) {
  if (parent.has_value()) {
    container_item(*parent);
  }
  return XmlTextRef{lifetime_, parent, name};
}

XmlFragmentRef::XmlFragmentRef(std::shared_ptr<DocLifetime> lifetime, std::optional<ID> parent,
                               std::string_view name)
    : lifetime_(std::move(lifetime)), parent_(parent), name_(name) {}

bool XmlFragmentRef::connected() const { return lifetime_ != nullptr && lifetime_->doc != nullptr; }

bool XmlFragmentRef::same_as(const XmlFragmentRef& other) const {
  return lifetime_ == other.lifetime_ && parent_ == other.parent_ && name_ == other.name_;
}

std::size_t XmlFragmentRef::length() const {
  return connected() ? lifetime_->doc->sequence_length(parent_, name_) : 0;
}

std::optional<XmlNodeRef> XmlFragmentRef::get(std::size_t index) const {
  if (!connected()) {
    return std::nullopt;
  }
  const std::optional<ID> child = lifetime_->doc->xml_child(parent_, name_, index);
  if (!child.has_value()) {
    return std::nullopt;
  }
  return XmlNodeRef{lifetime_, *child, {}, kind_of_ref(lifetime_->doc->xml_kind_of(*child))};
}

std::vector<XmlNodeRef> XmlFragmentRef::to_array() const {
  std::vector<XmlNodeRef> nodes;
  const std::size_t count = length();
  nodes.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    if (std::optional<XmlNodeRef> node = get(index); node.has_value()) {
      nodes.push_back(std::move(*node));
    }
  }
  return nodes;
}

std::vector<XmlNodeRef> XmlFragmentRef::slice(std::ptrdiff_t start, std::ptrdiff_t end) const {
  const std::ptrdiff_t count = static_cast<std::ptrdiff_t>(length());
  if (start < 0) {
    start += count;
  }
  if (end < 0) {
    end += count;
  }
  start = std::max<std::ptrdiff_t>(start, 0);
  end = std::min<std::ptrdiff_t>(end, count);
  std::vector<XmlNodeRef> nodes;
  for (std::ptrdiff_t index = start; index < end; ++index) {
    if (std::optional<XmlNodeRef> node = get(static_cast<std::size_t>(index));
        node.has_value()) {
      nodes.push_back(std::move(*node));
    }
  }
  return nodes;
}

std::optional<XmlNodeRef> XmlFragmentRef::first_child() const { return get(0); }

XmlNodeRef XmlFragmentRef::node() const {
  return XmlNodeRef{lifetime_, parent_, name_, XmlKind::fragment};
}

std::string XmlFragmentRef::key() const {
  return node_key(parent_, name_, XmlKind::fragment);
}

std::string XmlFragmentRef::to_string() const {
  return connected() ? lifetime_->doc->xml_render(parent_, name_, xml_fragment_ref, 0)
                     : std::string();
}

std::optional<XmlElementRef> XmlFragmentRef::insert_element(std::size_t index,
                                                           std::string_view node_name) {
  if (!connected()) {
    return std::nullopt;
  }
  const std::optional<ID> id =
      lifetime_->doc->xml_insert(parent_, name_, index, xml_element_ref, node_name);
  if (!id.has_value()) {
    return std::nullopt;
  }
  return XmlElementRef{lifetime_, *id, {}};
}

std::optional<XmlTextRef> XmlFragmentRef::insert_text(std::size_t index) {
  if (!connected()) {
    return std::nullopt;
  }
  const std::optional<ID> id =
      lifetime_->doc->xml_insert(parent_, name_, index, xml_text_ref, {});
  if (!id.has_value()) {
    return std::nullopt;
  }
  return XmlTextRef{lifetime_, *id, {}};
}

std::optional<XmlElementRef> XmlFragmentRef::insert_element_after(const XmlNodeRef& reference,
                                                                 std::string_view node_name) {
  if (!connected() || !reference.connected() || !reference.parent_.has_value()) {
    return std::nullopt;
  }
  const std::optional<std::size_t> index = lifetime_->doc->xml_index(*reference.parent_);
  if (!index.has_value()) {
    return std::nullopt;
  }
  return insert_element(*index + 1, node_name);
}

std::optional<XmlTextRef> XmlFragmentRef::insert_text_after(const XmlNodeRef& reference) {
  if (!connected() || !reference.connected() || !reference.parent_.has_value()) {
    return std::nullopt;
  }
  const std::optional<std::size_t> index = lifetime_->doc->xml_index(*reference.parent_);
  if (!index.has_value()) {
    return std::nullopt;
  }
  return insert_text(*index + 1);
}

bool XmlFragmentRef::erase(std::size_t index, std::size_t length) {
  return connected() && lifetime_->doc->sequence_erase(parent_, name_, index, length);
}

Connection XmlFragmentRef::observe(XmlObserver observer, void* context) {
  if (!connected()) {
    return Connection{};
  }
  return Connection{lifetime_, lifetime_->doc->add_xml_observer(parent_, name_, observer, context)};
}

#if YCPP_FEATURE_DEEP_OBSERVE
Connection XmlFragmentRef::observe_deep(DeepObserver observer, void* context) {
  if (!connected()) {
    return Connection{};
  }
  return Connection{lifetime_, lifetime_->doc->add_deep_observer(parent_, name_, observer, context)};
}
#endif

XmlElementRef::XmlElementRef(std::shared_ptr<DocLifetime> lifetime, std::optional<ID> parent,
                             std::string_view name)
    : lifetime_(std::move(lifetime)), parent_(parent), name_(name) {}

bool XmlElementRef::connected() const { return lifetime_ != nullptr && lifetime_->doc != nullptr; }

bool XmlElementRef::same_as(const XmlElementRef& other) const {
  return lifetime_ == other.lifetime_ && parent_ == other.parent_ && name_ == other.name_;
}

std::string XmlElementRef::node_name() const {
  return connected() && parent_.has_value() ? lifetime_->doc->xml_name(*parent_) : std::string{};
}

XmlFragmentRef XmlElementRef::children() const { return XmlFragmentRef{lifetime_, parent_, {}}; }

std::size_t XmlElementRef::length() const { return children().length(); }

std::optional<XmlNodeRef> XmlElementRef::get(std::size_t index) const {
  return children().get(index);
}

std::optional<XmlElementRef> XmlElementRef::insert_element(std::size_t index,
                                                          std::string_view node_name) {
  return children().insert_element(index, node_name);
}

std::optional<XmlTextRef> XmlElementRef::insert_text(std::size_t index) {
  return children().insert_text(index);
}

bool XmlElementRef::erase(std::size_t index, std::size_t length) {
  return children().erase(index, length);
}

MapRef XmlElementRef::attributes() const {
  // MapRef's constructor reaches the document for its memory resource: an inert handle has none.
  return connected() ? MapRef{lifetime_, parent_, {}} : MapRef{};
}

std::optional<Any> XmlElementRef::get_attribute(std::string_view key) const {
  return connected() ? attributes().get(key) : std::nullopt;
}

bool XmlElementRef::set_attribute(std::string_view key, const Any& value) {
  return connected() && attributes().set(key, value).has_value();
}

bool XmlElementRef::remove_attribute(std::string_view key) {
  return connected() && attributes().erase(key);
}

bool XmlElementRef::has_attribute(std::string_view key) const {
  return connected() && attributes().contains(key);
}

std::vector<std::pair<std::string, Any>> XmlElementRef::get_attributes() const {
  std::vector<std::pair<std::string, Any>> entries;
  if (connected()) {
    attributes().for_each(&collect_attribute, &entries);
  }
  return entries;
}

std::optional<XmlNodeRef> XmlElementRef::sibling(std::ptrdiff_t delta) const {
  if (!connected() || !parent_.has_value()) {
    return std::nullopt;
  }
  const std::optional<Doc::XmlSpot> spot = lifetime_->doc->xml_spot(*parent_);
  const std::optional<std::size_t> index = lifetime_->doc->xml_index(*parent_);
  if (!spot.has_value() || !index.has_value()) {
    return std::nullopt;
  }
  const std::ptrdiff_t target = static_cast<std::ptrdiff_t>(*index) + delta;
  if (target < 0) {
    return std::nullopt;
  }
  const std::optional<ID> sibling =
      lifetime_->doc->xml_child(spot->parent, spot->name, static_cast<std::size_t>(target));
  if (!sibling.has_value()) {
    return std::nullopt;
  }
  return XmlNodeRef{lifetime_, *sibling, {},
                    kind_of_ref(lifetime_->doc->xml_kind_of(*sibling))};
}

std::optional<XmlNodeRef> XmlElementRef::next_sibling() const { return sibling(1); }

std::optional<XmlNodeRef> XmlElementRef::prev_sibling() const { return sibling(-1); }

XmlNodeRef XmlElementRef::node() const {
  return XmlNodeRef{lifetime_, parent_, name_, XmlKind::element};
}

std::string XmlElementRef::key() const {
  return node_key(parent_, name_, XmlKind::element);
}

std::string XmlElementRef::to_string() const {
  return connected() ? lifetime_->doc->xml_render(parent_, {}, xml_element_ref, 0) : std::string();
}

Connection XmlElementRef::observe(XmlObserver observer, void* context) {
  return connected() ? children().observe(observer, context) : Connection{};
}

#if YCPP_FEATURE_DEEP_OBSERVE
Connection XmlElementRef::observe_deep(DeepObserver observer, void* context) {
  return connected() ? children().observe_deep(observer, context) : Connection{};
}
#endif

XmlTextRef::XmlTextRef(std::shared_ptr<DocLifetime> lifetime, std::optional<ID> parent,
                       std::string_view name)
    : lifetime_(std::move(lifetime)), parent_(parent), name_(name) {}

bool XmlTextRef::connected() const { return lifetime_ != nullptr && lifetime_->doc != nullptr; }

bool XmlTextRef::same_as(const XmlTextRef& other) const {
  return lifetime_ == other.lifetime_ && parent_ == other.parent_ && name_ == other.name_;
}

TextRef XmlTextRef::text() const {
  // TextRef's constructor reaches the document for its memory resource: an inert handle has none.
  return connected() ? TextRef{lifetime_, parent_, name_} : TextRef{};
}

std::size_t XmlTextRef::length() const { return connected() ? text().length() : 0; }

std::vector<Any> XmlTextRef::to_delta() const {
  return connected() ? text().to_delta() : std::vector<Any>{};
}

MapRef XmlTextRef::attributes() const {
  // MapRef's constructor reaches the document for its memory resource: an inert handle has none.
  return connected() ? MapRef{lifetime_, parent_, {}} : MapRef{};
}

XmlNodeRef XmlTextRef::node() const {
  return XmlNodeRef{lifetime_, parent_, name_, XmlKind::text};
}

std::string XmlTextRef::key() const {
  return node_key(parent_, name_, XmlKind::text);
}

std::optional<XmlNodeRef> XmlTextRef::sibling(std::ptrdiff_t delta) const {
  if (!connected() || !parent_.has_value()) {
    return std::nullopt;
  }
  const std::optional<Doc::XmlSpot> spot = lifetime_->doc->xml_spot(*parent_);
  const std::optional<std::size_t> index = lifetime_->doc->xml_index(*parent_);
  if (!spot.has_value() || !index.has_value()) {
    return std::nullopt;
  }
  const std::ptrdiff_t target = static_cast<std::ptrdiff_t>(*index) + delta;
  if (target < 0) {
    return std::nullopt;
  }
  const std::optional<ID> sibling =
      lifetime_->doc->xml_child(spot->parent, spot->name, static_cast<std::size_t>(target));
  if (!sibling.has_value()) {
    return std::nullopt;
  }
  return XmlNodeRef{lifetime_, *sibling, {},
                    kind_of_ref(lifetime_->doc->xml_kind_of(*sibling))};
}

std::optional<XmlNodeRef> XmlTextRef::next_sibling() const { return sibling(1); }

std::optional<XmlNodeRef> XmlTextRef::prev_sibling() const { return sibling(-1); }

std::string XmlTextRef::to_string() const {
  return connected() ? lifetime_->doc->xml_render(parent_, {}, xml_text_ref, 0) : std::string();
}

Connection XmlTextRef::observe(XmlObserver observer, void* context) {
  if (!connected()) {
    return Connection{};
  }
  return Connection{lifetime_, lifetime_->doc->add_xml_observer(parent_, name_, observer, context)};
}

#if YCPP_FEATURE_DEEP_OBSERVE
Connection XmlTextRef::observe_deep(DeepObserver observer, void* context) {
  if (!connected()) {
    return Connection{};
  }
  return Connection{lifetime_, lifetime_->doc->add_deep_observer(parent_, name_, observer, context)};
}
#endif

XmlHookRef::XmlHookRef(std::shared_ptr<DocLifetime> lifetime, std::optional<ID> parent,
                       std::string_view name)
    : lifetime_(std::move(lifetime)), parent_(parent), name_(name) {}

bool XmlHookRef::connected() const { return lifetime_ != nullptr && lifetime_->doc != nullptr; }

bool XmlHookRef::same_as(const XmlHookRef& other) const {
  return lifetime_ == other.lifetime_ && parent_ == other.parent_ && name_ == other.name_;
}

std::string XmlHookRef::hook_name() const {
  return connected() && parent_.has_value() ? lifetime_->doc->xml_name(*parent_) : std::string{};
}

MapRef XmlHookRef::map() const {
  // Same inert-handle hazard as XmlElementRef::attributes.
  return connected() ? MapRef{lifetime_, parent_, {}} : MapRef{};
}

std::string XmlHookRef::to_string() const {
  return connected() ? std::string("[object Object]") : std::string();
}

XmlNodeRef::XmlNodeRef(std::shared_ptr<DocLifetime> lifetime, std::optional<ID> parent,
                       std::string_view name, XmlKind kind)
    : lifetime_(std::move(lifetime)), parent_(parent), name_(name), kind_(kind) {}

bool XmlNodeRef::connected() const { return lifetime_ != nullptr && lifetime_->doc != nullptr; }

XmlKind XmlNodeRef::kind() const { return kind_; }

bool XmlNodeRef::same_as(const XmlNodeRef& other) const {
  return lifetime_ == other.lifetime_ && parent_ == other.parent_ && kind_ == other.kind_;
}

std::string XmlNodeRef::to_string() const {
  return connected() && parent_.has_value() ? lifetime_->doc->xml_node_render(*parent_, 0)
                                            : std::string();
}

std::optional<XmlNodeRef> XmlNodeRef::parent_node() const {
  if (!connected() || !parent_.has_value()) {
    return std::nullopt;
  }
  const std::optional<Doc::XmlSpot> spot = lifetime_->doc->xml_spot(*parent_);
  if (!spot.has_value()) {
    return std::nullopt;
  }
  if (spot->parent.has_value()) {
    const XmlKind kind = kind_of_ref(lifetime_->doc->xml_kind_of(*spot->parent));
    return XmlNodeRef{lifetime_, *spot->parent, {}, kind};
  }
  if (!spot->name.empty()) {
    return XmlNodeRef{lifetime_, std::nullopt, spot->name, XmlKind::fragment};
  }
  return std::nullopt;
}

XmlElementRef as_element(const XmlNodeRef& node) {
  if (node.kind() != XmlKind::element) {
    return {};
  }
  return XmlElementRef{node.lifetime_, node.parent_, node.name_};
}

XmlTextRef as_text(const XmlNodeRef& node) {
  if (node.kind() != XmlKind::text) {
    return {};
  }
  return XmlTextRef{node.lifetime_, node.parent_, node.name_};
}

XmlHookRef as_hook(const XmlNodeRef& node) {
  if (node.kind() != XmlKind::hook) {
    return {};
  }
  return XmlHookRef{node.lifetime_, node.parent_, node.name_};
}

XmlFragmentRef as_fragment(const XmlNodeRef& node) {
  if (node.kind() != XmlKind::fragment) {
    return {};
  }
  return XmlFragmentRef{node.lifetime_, node.parent_, node.name_};
}

}
