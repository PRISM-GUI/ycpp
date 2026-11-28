// yjs/src/types/YMap.js and the map helpers of yjs/src/types/AbstractType.js
#include "ycpp/map.hpp"

#include "ycpp/array.hpp"
#include "ycpp/text.hpp"
#if YCPP_FEATURE_XML
#include "ycpp/xml.hpp"
#endif

#include "ycpp/utf8.hpp"

#include "ycpp/encoding.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ycpp {

namespace {

// typeMapSet picks ContentBinary for a Uint8Array and ContentAny for everything else this build can
// hold; AbstractType values reach the doc through MapRef::map instead.
Content value_content(const Any& value, std::pmr::memory_resource* memory) {
  if (value.kind() == AnyKind::binary) {
    const std::span<const byte> bytes = value.as_binary();
    return ContentBinary{std::pmr::vector<byte>(bytes.begin(), bytes.end(), memory)};
  }
  return Content{std::in_place_type<ContentAny>, value};
}

}

MapRef Doc::map(std::string_view root_name) {
  // A root name is a string a peer will read back, so an ill-formed one gets no handle at all.
  if (!utf8::is_valid(root_name)) {
    return MapRef{};
  }
  container_root(root_name).type_ref = map_ref;
  return MapRef{lifetime_, std::nullopt, root_name};
}

MapRef Doc::map_handle(std::optional<ID> parent, std::string_view name) {
  if (!utf8::is_valid(name)) {
    return MapRef{};
  }
  if (parent.has_value()) {
    container_item(*parent);
  } else {
    container_root(name).type_ref = map_ref;
  }
  return MapRef{lifetime_, parent, name};
}

const Item* MapRef::value_item(std::string_view key) const {
  if (doc() == nullptr) {
    return nullptr;
  }
  const Doc::Container* box =
      parent_.has_value() ? doc()->find_container(parent_, {}) : doc()->find_root(name_);
  if (box == nullptr) {
    return nullptr;
  }
  const ID* value = box->keys.find(key);
  return value == nullptr ? nullptr : doc()->store_.item_at(*value);
}

std::size_t MapRef::size() const {
  if (doc() == nullptr) {
    return 0;
  }
  const Doc::Container* box =
      parent_.has_value() ? doc()->find_container(parent_, {}) : doc()->find_root(name_);
  return box == nullptr ? 0 : box->key_count;
}

bool MapRef::contains(std::string_view key) const {
  const Item* item = value_item(key);
  return item != nullptr && !item->deleted;
}

std::optional<Any> MapRef::get(std::string_view key) const {
  const Item* item = value_item(key);
  if (item == nullptr || item->deleted) {
    return std::nullopt;
  }
  return doc()->item_any(*item);
}

std::expected<void, Error> MapRef::set(std::string_view key, const Any& value) {
  if (doc() == nullptr) {
    return std::unexpected(Error::unsupported);
  }
  if (!utf8::is_valid(key)) {
    return std::unexpected(Error::malformed);
  }
  if (const auto problem = any_writable(value, max_any_depth)) {
    return std::unexpected(*problem);
  }
  if (!doc()->local_set(parent_, name_, key, value_content(value, doc()->memory()))) {
    return std::unexpected(Error::clock_exhausted);
  }
  return {};
}

bool MapRef::erase(std::string_view key) {
  if (doc() == nullptr || !utf8::is_valid(key) || !contains(key)) {
    return false;
  }
  doc()->local_erase(parent_, name_, key);
  return true;
}

void MapRef::clear() {
  if (doc() == nullptr) {
    return;
  }
  doc()->begin_local();
  const Doc::Container* box =
      parent_.has_value() ? doc()->find_container(parent_, {}) : doc()->find_root(name_);
  if (box != nullptr) {
    for (const KeyIndex::Entry& entry : box->keys.entries()) {
      Item* item = doc()->store_.item_at(entry.id);
      if (item != nullptr && !item->deleted) {
        doc()->delete_range(item->id, content_length(item->content));
      }
    }
  }
  doc()->finish_local();
}

MapRef MapRef::map(std::string_view key) {
  if (doc() == nullptr) {
    return MapRef{};
  }
  // A nested map's key is a parentSub a peer will read back, so it goes through the same check as
  // any other write: an ill-formed one gets no handle and creates nothing.
  if (!utf8::is_valid(key)) {
    return MapRef{};
  }
  const Item* current = value_item(key);
  if (current != nullptr && !current->deleted) {
    const Item* typed = nested_type(current, map_ref);
    return typed == nullptr ? MapRef{} : MapRef{lifetime_, typed->id, {}};
  }
  if (!doc()->local_set(parent_, name_, key,
                        Content{ContentType{map_ref, std::pmr::string(doc()->memory())}})) {
    return MapRef{};
  }
  const Item* created = value_item(key);
  if (created == nullptr) {
    return MapRef{};
  }
  return MapRef{lifetime_, created->id, {}};
}

#if YCPP_FEATURE_ARRAY
ArrayRef MapRef::array(std::string_view key) {
  if (doc() == nullptr || !utf8::is_valid(key)) {
    return ArrayRef{};
  }
  const Item* current = value_item(key);
  if (current != nullptr && !current->deleted) {
    const Item* typed = nested_type(current, array_ref);
    return typed == nullptr ? ArrayRef{} : ArrayRef{lifetime_, typed->id, {}};
  }
  if (!doc()->local_set(parent_, name_, key,
                        Content{ContentType{array_ref, std::pmr::string(doc()->memory())}})) {
    return ArrayRef{};
  }
  const Item* created = value_item(key);
  return created == nullptr ? ArrayRef{} : ArrayRef{lifetime_, created->id, {}};
}

ArrayRef MapRef::child_array(std::string_view key) const {
  const Item* item = doc() == nullptr ? nullptr : nested_type(value_item(key), array_ref);
  return item == nullptr ? ArrayRef{} : ArrayRef{lifetime_, item->id, {}};
}
#else
ArrayRef MapRef::array(std::string_view) {
  return ArrayRef{};
}

ArrayRef MapRef::child_array(std::string_view) const {
  return ArrayRef{};
}
#endif

#if YCPP_FEATURE_TEXT
TextRef MapRef::text(std::string_view key) {
  if (doc() == nullptr || !utf8::is_valid(key)) {
    return TextRef{};
  }
  const Item* current = value_item(key);
  if (current != nullptr && !current->deleted) {
    const Item* typed = nested_type(current, text_ref);
    return typed == nullptr ? TextRef{} : TextRef{lifetime_, typed->id, {}};
  }
  if (!doc()->local_set(parent_, name_, key,
                        Content{ContentType{text_ref, std::pmr::string(doc()->memory())}})) {
    return TextRef{};
  }
  const Item* created = value_item(key);
  return created == nullptr ? TextRef{} : TextRef{lifetime_, created->id, {}};
}

TextRef MapRef::child_text(std::string_view key) const {
  const Item* item = doc() == nullptr ? nullptr : nested_type(value_item(key), text_ref);
  return item == nullptr ? TextRef{} : TextRef{lifetime_, item->id, {}};
}
#else
TextRef MapRef::text(std::string_view) {
  return TextRef{};
}

TextRef MapRef::child_text(std::string_view) const {
  return TextRef{};
}
#endif

std::optional<MapRef> MapRef::child(std::string_view key) const {
  const Item* item = doc() == nullptr ? nullptr : nested_type(value_item(key), map_ref);
  return item == nullptr ? std::nullopt : std::optional<MapRef>(MapRef{lifetime_, item->id, {}});
}

#if YCPP_FEATURE_XML
XmlFragmentRef MapRef::make_xml_fragment(std::string_view key) {
  if (doc() == nullptr || !utf8::is_valid(key)) {
    return XmlFragmentRef{};
  }
  const Item* current = value_item(key);
  if (current != nullptr && !current->deleted) {
    const Item* typed = nested_type(current, xml_fragment_ref);
    return typed == nullptr ? XmlFragmentRef{} : XmlFragmentRef{lifetime_, typed->id, {}};
  }
  if (!doc()->local_set(parent_, name_, key,
                        Content{ContentType{xml_fragment_ref,
                                            std::pmr::string(doc()->memory())}})) {
    return XmlFragmentRef{};
  }
  const Item* created = value_item(key);
  return created == nullptr ? XmlFragmentRef{} : XmlFragmentRef{lifetime_, created->id, {}};
}

XmlFragmentRef MapRef::child_xml_fragment(std::string_view key) const {
  const Item* item = doc() == nullptr ? nullptr : nested_type(value_item(key), xml_fragment_ref);
  return item == nullptr ? XmlFragmentRef{} : XmlFragmentRef{lifetime_, item->id, {}};
}
#endif

void MapRef::for_each(Visitor visitor, void* context) const {
  if (doc() == nullptr || visitor == nullptr) {
    return;
  }
  const Doc::Container* box =
      parent_.has_value() ? doc()->find_container(parent_, {}) : doc()->find_root(name_);
  if (box == nullptr) {
    return;
  }
  for (const KeyIndex::Entry& entry : box->keys.entries()) {
    const Item* item = doc()->store_.item_at(entry.id);
    if (item == nullptr || item->deleted) {
      continue;
    }
    const std::optional<Any> value = doc()->item_any(*item);
    if (value.has_value()) {
      visitor(context, box->keys.key(entry), *value);
    }
  }
}

std::string MapRef::to_json() const {
  if (doc() == nullptr) {
    return "{}";
  }
  return doc()->container_json(parent_, name_);
}

Connection MapRef::observe(MapObserver handler, void* context) {
  if (doc() == nullptr) {
    return Connection{};
  }
  return Connection{doc()->lifetime_, doc()->add_map_observer(parent_, name_, handler, context)};
}

#if YCPP_FEATURE_DEEP_OBSERVE
Connection MapRef::observe_deep(DeepObserver handler, void* context) {
  if (doc() == nullptr) {
    return Connection{};
  }
  return Connection{doc()->lifetime_, doc()->add_deep_observer(parent_, name_, handler, context)};
}
#endif

}
