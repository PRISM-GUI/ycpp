// yjs/src/types/YXml{Fragment,Element,Text,Hook}.js and yjs/src/utils/YXmlEvent.js
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/config.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/map.hpp"
#include "ycpp/text.hpp"

namespace ycpp {

// The four kinds of node a fragment holds. Yjs tells them apart by the ContentType ref they carry.
enum class XmlKind : std::uint8_t { fragment, element, text, hook };

class XmlNodeRef;
class XmlFragmentRef;
class XmlElementRef;
class XmlTextRef;
class XmlHookRef;

// YXmlFragment: an ordered list of nodes, and the children of an element. A root fragment is named
// like any other root type; a nested one is held by the type item the caller read it from.
class XmlFragmentRef {
public:
  XmlFragmentRef() = default;

  bool connected() const;
  bool same_as(const XmlFragmentRef& other) const;

  // The container this fragment lives in, the way an undo manager scope names it; see MapRef.
  std::optional<ID> scope_parent() const { return parent_; }
  std::string_view scope_name() const { return name_; }

  std::size_t length() const;
  std::optional<XmlNodeRef> get(std::size_t index) const;
  std::vector<XmlNodeRef> to_array() const;
  std::vector<XmlNodeRef> slice(std::ptrdiff_t start, std::ptrdiff_t end) const;
  std::optional<XmlNodeRef> first_child() const;

  // YXmlFragment.toString: every child's own rendering, concatenated.
  std::string to_string() const;
  std::string to_json() const { return to_string(); }

  // typeListInsertGenerics with a new type item; nothing when the index is past the end.
  std::optional<XmlElementRef> insert_element(std::size_t index, std::string_view node_name);
  std::optional<XmlTextRef> insert_text(std::size_t index);
  // YXmlFragment.insertAfter with a node already in this fragment as the reference.
  std::optional<XmlElementRef> insert_element_after(const XmlNodeRef& reference,
                                                    std::string_view node_name);
  std::optional<XmlTextRef> insert_text_after(const XmlNodeRef& reference);
  bool erase(std::size_t index, std::size_t length = 1);

  // This node as a fragment of its own, for callers that walk upwards.
  XmlNodeRef node() const;

  // A stable identity within the document, for maps and sets of nodes.
  std::string key() const;

  Connection observe(XmlObserver observer, void* context = nullptr);
#if YCPP_FEATURE_DEEP_OBSERVE
  Connection observe_deep(DeepObserver observer, void* context = nullptr);
#endif

private:
  friend class Doc;
  friend class XmlElementRef;
  friend class ArrayRef;
  friend class MapRef;
  friend XmlFragmentRef as_fragment(const XmlNodeRef& node);
  XmlFragmentRef(std::shared_ptr<DocLifetime> lifetime, std::optional<ID> parent,
                 std::string_view name);

  std::shared_ptr<DocLifetime> lifetime_;
  std::optional<ID> parent_;
  std::pmr::string name_;
};

// YXmlElement: a fragment plus a node name and an attribute map.
class XmlElementRef {
public:
  XmlElementRef() = default;

  bool connected() const;
  bool same_as(const XmlElementRef& other) const;

  std::string node_name() const;

  // The children, as the fragment half of the type.
  XmlFragmentRef children() const;
  std::size_t length() const;
  std::optional<XmlNodeRef> get(std::size_t index) const;
  std::optional<XmlElementRef> insert_element(std::size_t index, std::string_view node_name);
  std::optional<XmlTextRef> insert_text(std::size_t index);
  bool erase(std::size_t index, std::size_t length = 1);

  // The attributes are the map half of the same type (Yjs typeMap* over the element).
  MapRef attributes() const;
  std::optional<Any> get_attribute(std::string_view key) const;
  bool set_attribute(std::string_view key, const Any& value);
  bool remove_attribute(std::string_view key);
  bool has_attribute(std::string_view key) const;
  std::vector<std::pair<std::string, Any>> get_attributes() const;

  std::optional<XmlNodeRef> next_sibling() const;
  std::optional<XmlNodeRef> prev_sibling() const;

  // This element as a node, for callers that walk upwards.
  XmlNodeRef node() const;

  // A stable identity within the document, for maps and sets of nodes.
  std::string key() const;

  // YXmlElement.toString: a lowercased tag, attributes sorted by key, then the children. Like Yjs,
  // the text and attribute values are not escaped, so this is a rendering and not well-formed XML.
  std::string to_string() const;

  Connection observe(XmlObserver observer, void* context = nullptr);
#if YCPP_FEATURE_DEEP_OBSERVE
  Connection observe_deep(DeepObserver observer, void* context = nullptr);
#endif

private:
  friend class Doc;
  friend class XmlFragmentRef;
  friend XmlElementRef as_element(const XmlNodeRef& node);
  XmlElementRef(std::shared_ptr<DocLifetime> lifetime, std::optional<ID> parent,
                std::string_view name);
  std::optional<XmlNodeRef> sibling(std::ptrdiff_t delta) const;

  std::shared_ptr<DocLifetime> lifetime_;
  std::optional<ID> parent_;
  std::pmr::string name_;
};

// YXmlText: a text type that renders as markup carrying its formatting as nested elements.
class XmlTextRef {
public:
  XmlTextRef() = default;

  bool connected() const;
  bool same_as(const XmlTextRef& other) const;

  // The text half: YXmlText extends YText and shares all of its operations.
  TextRef text() const;
  std::size_t length() const;
  std::vector<Any> to_delta() const;

  // The attributes are the map half of the same type (Yjs typeMap* over the text).
  MapRef attributes() const;

  // This text as a node, for callers that walk upwards.
  XmlNodeRef node() const;

  // A stable identity within the document, for maps and sets of nodes.
  std::string key() const;

  std::optional<XmlNodeRef> next_sibling() const;
  std::optional<XmlNodeRef> prev_sibling() const;

  std::string to_string() const;
  std::string to_json() const { return to_string(); }

  // YXmlText reports a YXmlEvent like the other nodes, not a text event.
  Connection observe(XmlObserver observer, void* context = nullptr);
#if YCPP_FEATURE_DEEP_OBSERVE
  Connection observe_deep(DeepObserver observer, void* context = nullptr);
#endif

private:
  friend class Doc;
  friend class XmlFragmentRef;
  friend XmlTextRef as_text(const XmlNodeRef& node);
  XmlTextRef(std::shared_ptr<DocLifetime> lifetime, std::optional<ID> parent,
             std::string_view name);
  std::optional<XmlNodeRef> sibling(std::ptrdiff_t delta) const;

  std::shared_ptr<DocLifetime> lifetime_;
  std::optional<ID> parent_;
  std::pmr::string name_;
};

// YXmlHook: a map with a name, for integrations that store their own structure in a document.
class XmlHookRef {
public:
  XmlHookRef() = default;

  bool connected() const;
  bool same_as(const XmlHookRef& other) const;

  std::string hook_name() const;
  MapRef map() const;
  // YXmlHook does not override toString, so Yjs renders it as Object.prototype's.
  std::string to_string() const;

private:
  friend class Doc;
  friend class XmlFragmentRef;
  friend XmlHookRef as_hook(const XmlNodeRef& node);
  XmlHookRef(std::shared_ptr<DocLifetime> lifetime, std::optional<ID> parent,
             std::string_view name);

  std::shared_ptr<DocLifetime> lifetime_;
  std::optional<ID> parent_;
  std::pmr::string name_;
};

// One node of a fragment as a reader gets it: what kind it is, and its own rendering.
class XmlNodeRef {
public:
  XmlNodeRef() = default;

  bool connected() const;
  XmlKind kind() const;
  bool same_as(const XmlNodeRef& other) const;

  std::string to_string() const;
  std::string to_json() const { return to_string(); }

  // The node this one sits in: its parent type, or the root fragment it belongs to.
  std::optional<XmlNodeRef> parent_node() const;

private:
  friend class Doc;
  friend class XmlFragmentRef;
  friend class XmlElementRef;
  friend class XmlTextRef;
  friend class XmlHookRef;
  friend XmlElementRef as_element(const XmlNodeRef& node);
  friend XmlTextRef as_text(const XmlNodeRef& node);
  friend XmlHookRef as_hook(const XmlNodeRef& node);
  friend XmlFragmentRef as_fragment(const XmlNodeRef& node);
  XmlNodeRef(std::shared_ptr<DocLifetime> lifetime, std::optional<ID> parent,
             std::string_view name, XmlKind kind);

  std::shared_ptr<DocLifetime> lifetime_;
  std::optional<ID> parent_;
  std::pmr::string name_;
  XmlKind kind_ = XmlKind::fragment;
};

// The typed handle for a node, or an inert one when the node is another kind.
XmlElementRef as_element(const XmlNodeRef& node);
XmlTextRef as_text(const XmlNodeRef& node);
XmlHookRef as_hook(const XmlNodeRef& node);
XmlFragmentRef as_fragment(const XmlNodeRef& node);

}
