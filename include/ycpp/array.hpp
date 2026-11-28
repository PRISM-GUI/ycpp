#pragma once

#include <cstddef>
#include <expected>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#if YCPP_FEATURE_ARRAY
#include "ycpp/relative_position.hpp"
#endif

namespace ycpp {

class MapRef;
class TextRef;
class XmlFragmentRef;

// A cheap handle on an array: a root one (Doc::array) or a nested one (MapRef::array). Every write
// goes through the document's own sequence helpers, so values are validated and each call is its own
// transaction. It reaches its document through the document's lifetime block, so it follows a moved
// Doc and goes inert once the Doc is gone.
class ArrayRef {
public:
  ArrayRef() = default;

  bool connected() const { return doc() != nullptr; }
  bool same_as(const ArrayRef& other) const;

  // The container this array lives in, the way an undo manager scope names it; see MapRef.
  std::optional<ID> scope_parent() const { return parent_; }
  std::string_view scope_name() const { return name_; }

  std::size_t length() const;
  std::string to_json() const;

  std::optional<Any> get(std::size_t index) const;
  std::vector<Any> slice(std::ptrdiff_t start, std::ptrdiff_t end) const;

  // Out-of-range indices and unwritable values are rejected, leaving the array unchanged.
  bool insert(std::size_t index, std::span<const Any> values);
  bool push_back(const Any& value);
  bool push_front(const Any& value);
  bool erase(std::size_t index, std::size_t length);

  // YArray.insert with a shared type: the element is a map, a text or an array of its own. The
  // returned handle is disconnected when the index is out of range.
  MapRef insert_map(std::size_t index);
  TextRef insert_text(std::size_t index);
  ArrayRef insert_array(std::size_t index);

  // Read-only lookups of an existing element: a disconnected handle when the index is out of range,
  // the element is not a nested type, or it is a nested type of another kind.
  MapRef child_map(std::size_t index) const;
  TextRef child_text(std::size_t index) const;
  ArrayRef child_array(std::size_t index) const;

#if YCPP_FEATURE_XML
  // Yjs stores an xml fragment as one element of the list (ContentType).
  XmlFragmentRef insert_xml_fragment(std::size_t index);
  XmlFragmentRef child_xml_fragment(std::size_t index) const;
#endif

#if YCPP_FEATURE_SUBDOC
  // Yjs stores a document as one element of the list (ContentDoc); it becomes a subdocument of this
  // one. The document is shared, so a handle read back keeps it alive after the element is deleted.
  bool insert_doc(std::size_t index, const std::shared_ptr<Doc>& doc);
  std::shared_ptr<Doc> child_doc(std::size_t index) const;
#endif

  // One call per transaction that changed this array, with Yjs's YArrayEvent delta.
  Connection observe(ArrayObserver observer, void* context = nullptr);

  // observeDeep: one call per transaction, with every event under this array.
#if YCPP_FEATURE_DEEP_OBSERVE
  Connection observe_deep(DeepObserver observer, void* context = nullptr);
#endif

#if YCPP_FEATURE_ARRAY
  // YArray.sticky_index: the position at `index`, in a form later edits carry along.
  std::optional<RelativePosition> sticky_index(std::size_t index, std::int32_t assoc = 0) const;
#endif

  // YEvent.changes for a YArray: `retain` / `insert` / `delete` over the elements the transaction
  // touched, with a trailing retain left out.
  static std::vector<Any> delta(Doc& doc, const Doc::Container& box, const StateVector& before,
                               const DeleteSet& deletes);

private:
  friend class Doc;
  friend class MapRef;
  friend class TextRef;

  ArrayRef(std::shared_ptr<DocLifetime> lifetime, std::optional<ID> parent, std::string_view name)
      : lifetime_(std::move(lifetime)), parent_(parent),
        name_(name, lifetime_->doc->memory()) {}

  Doc* doc() const { return lifetime_ != nullptr ? lifetime_->doc : nullptr; }

  std::shared_ptr<DocLifetime> lifetime_;
  std::optional<ID> parent_;
  std::pmr::string name_;
};

}  // namespace ycpp
