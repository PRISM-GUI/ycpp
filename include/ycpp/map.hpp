// yjs/src/types/YMap.js and the map helpers of yjs/src/types/AbstractType.js
#pragma once

#include <cstddef>
#include <memory_resource>
#include <optional>
#include <string>
#include <string_view>

#include "ycpp/any.hpp"
#include <expected>

#include "ycpp/doc.hpp"
#include "ycpp/item.hpp"

namespace ycpp {

class ArrayRef;
class TextRef;
class XmlFragmentRef;

// A map shared type: a root map (Doc::map) or a nested one (MapRef::map). A handle reaches its
// document through the document's lifetime block, so it follows a moved Doc and goes inert (every
// call a no-op) once the Doc is gone.
// A handle to a map; it does not outlive its Doc (a Connection does, and is safe).
class MapRef {
public:
  MapRef() = default;

  bool connected() const { return doc() != nullptr; }
  bool same_as(const MapRef& other) const { return doc() == other.doc() && parent_ == other.parent_; }

  // The container this map lives in, the way an undo manager scope names it: a root type has no
  // parent, and a nested one is named by the item that holds it.
  std::optional<ID> scope_parent() const { return parent_; }
  std::string_view scope_name() const { return name_; }

  std::size_t size() const;
  bool contains(std::string_view key) const;
  // The value as an Any. A nested map arrives as a snapshot of its live entries, at most
  // max_any_depth levels deep: past that the snapshot stops (an Any that deep would recurse in its
  // own copy and destructor), and deeper maps are reached through map() instead.
  std::optional<Any> get(std::string_view key) const;
  // Error::too_deep when the value is nested deeper than peers accept: such an update could never
  // be applied, by them or by this document after a reload.
  std::expected<void, Error> set(std::string_view key, const Any& value);
  bool erase(std::string_view key);
  void clear();

  // The map under `key`, created when the key holds nothing. Disconnected when the key already
  // holds a value that is not a map.
  MapRef map(std::string_view key);
  // The array and text under `key`, with the same create-when-absent rule.
  ArrayRef array(std::string_view key);
  TextRef text(std::string_view key);

  // The map the key already holds, if it holds one: unlike map(), no value is created.
  std::optional<MapRef> child(std::string_view key) const;
  // Read-only lookups of an existing nested array/text: a disconnected handle when the key is
  // absent or holds a value or a nested type of another kind.
  ArrayRef child_array(std::string_view key) const;
  TextRef child_text(std::string_view key) const;

#if YCPP_FEATURE_XML
  // Yjs stores an xml fragment under a key as a shared type of its own (ContentType).
  XmlFragmentRef make_xml_fragment(std::string_view key);
  XmlFragmentRef child_xml_fragment(std::string_view key) const;
#endif

#if YCPP_FEATURE_SUBDOC
  // yjs/src/structs/ContentDoc.js: the key holds a whole document, which becomes a subdocument of
  // this one. The document is shared, so a handle read back keeps it alive after the key changes.
  bool set_doc(std::string_view key, const std::shared_ptr<Doc>& doc);
  // The document the key already holds, or null when it holds anything else.
  std::shared_ptr<Doc> child_doc(std::string_view key) const;
#endif

  // Visits every key whose value reads back as an Any. Nested maps are reached with map(), and
  // their snapshots stop at max_any_depth like get().
  using Visitor = void (*)(void* context, std::string_view key, const Any& value);
  void for_each(Visitor visitor, void* context) const;

  // JSON with sorted keys, Y.Map.toJSON() with nested maps expanded.
  std::string to_json() const;

  Connection observe(MapObserver handler, void* context = nullptr);

  // observeDeep: one call per transaction, with every event under this map.
#if YCPP_FEATURE_DEEP_OBSERVE
  Connection observe_deep(DeepObserver handler, void* context = nullptr);
#endif

private:
  friend class Doc;
  friend class ArrayRef;
  friend class TextRef;
  friend class XmlFragmentRef;
  friend class XmlElementRef;
  friend class XmlTextRef;
  friend class XmlHookRef;
  friend class XmlNodeRef;
  MapRef(std::shared_ptr<DocLifetime> lifetime, std::optional<ID> parent, std::string_view name)
      : lifetime_(std::move(lifetime)), parent_(parent),
        name_(name, lifetime_->doc->memory()) {}
  const Item* value_item(std::string_view key) const;

  Doc* doc() const { return lifetime_ != nullptr ? lifetime_->doc : nullptr; }

  std::shared_ptr<DocLifetime> lifetime_;
  std::optional<ID> parent_;
  std::pmr::string name_;
};

}
