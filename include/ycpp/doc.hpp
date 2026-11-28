// yjs/src/utils/Doc.js, with the apply path of yjs/src/utils/encoding.js applyUpdate
#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/config.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/error.hpp"
#include "ycpp/index.hpp"
#if YCPP_FEATURE_TEXT || YCPP_FEATURE_ARRAY
#include "ycpp/relative_position.hpp"
#endif
#include "ycpp/state_vector.hpp"
#include "ycpp/store.hpp"
#include "ycpp/update.hpp"

namespace ycpp {

class Doc;
class UndoManager;
struct Snapshot;
class ArrayRef;

// yjs createDocFromSnapshot: rebuild, in `target`, the document `origin` was at `snapshot`. The
// origin must have been built with gc disabled, since the snapshot does not hold the content the
// garbage collector threw away.
// The restored content equals Yjs's, but its struct boundaries do not: ycpp copies the origin's
// structs into a scratch store instead of splitting the origin like Yjs does, so the bytes
// encode_state_as_update writes for the same content can differ from Yjs's.
std::expected<void, Error> create_doc_from_snapshot(const Doc& origin, const Snapshot& snapshot,
                                                    Doc& target);
class MapRef;
class TextRef;
class XmlFragmentRef;
class XmlElementRef;
class XmlTextRef;
class XmlHookRef;

// The document's own address, kept alive by every Connection it handed out: the Doc clears it when
// it dies, so a handle held by a garbage-collected object becomes inert instead of dangling.
struct DocLifetime {
  Doc* doc = nullptr;
};

// Handle to an observer. Disconnecting is idempotent, and a Connection that outlives its Doc is
// inert: it holds a weak reference to the document's lifetime block, not the Doc itself.
class Connection {
public:
  Connection() = default;

  void disconnect();
  bool connected() const;

private:
  friend class Doc;
  friend class ArrayRef;
  friend class MapRef;
  friend class TextRef;
  friend class XmlFragmentRef;
  friend class XmlElementRef;
  friend class XmlTextRef;
  Connection(std::shared_ptr<DocLifetime> lifetime, std::uint64_t id)
      : lifetime_(std::move(lifetime)), id_(id) {}

  std::weak_ptr<DocLifetime> lifetime_;
  std::uint64_t id_ = 0;
};

// Called once per transaction that changed the document, with that transaction's v1 update.
using UpdateHandler = void (*)(void* context, std::span<const byte> update);

// What a transaction did to one map key, as YEvent.keys reports it.
enum class MapAction : std::uint8_t { added, updated, removed };

struct MapChange {
  std::pmr::string key;
  MapAction action = MapAction::added;
  // The value the key held before the transaction: absent for an add, and for a value this build
  // cannot read back as an Any (a nested map, JSON or embed).
  std::optional<Any> old_value;
};

// Called once per transaction that changed an observed map, with every key that changed.
using MapObserver = void (*)(void* context, std::span<const MapChange> changes);

// Called once per transaction that changed an observed text, with Yjs's delta for it: a list of
// `insert` / `retain` / `delete` operations, each optionally carrying `attributes`.
using TextObserver = void (*)(void* context, std::span<const Any> delta);

// Called once per transaction that changed an observed array, with Yjs's YArrayEvent delta: the same
// `insert` / `retain` / `delete` operations as a text event, over array elements instead of text.
using ArrayObserver = void (*)(void* context, std::span<const Any> delta);

// What kind of type an event reports on: YEvent.target.
#if YCPP_FEATURE_DEEP_OBSERVE
enum class EventKind : std::uint8_t { map, array, text };

// One step from the type a deep observer watches to the type that changed: a map key, or an index in
// an array or a text.
using PathStep = std::variant<std::pmr::string, std::size_t>;

// One changed type as one deep observer sees it: yjs/src/utils/YEvent.js, with `path` relative to the
// observed type (the event's currentTarget) instead of relative to the changed type.
class Event {
public:
  Event() = default;

  EventKind target_kind() const { return kind_; }
  // The kind of type the event reports on: array_ref, map_ref, text_ref, or one of the xml refs,
  // which target_kind alone cannot tell apart.
  std::uint32_t target_type_ref() const { return type_ref_; }
  // The changed type: the id of the type item that holds it, or nothing when it is a root type.
  std::optional<ID> target_parent() const { return parent_; }
  // The changed type's root name, empty for a nested type.
  std::string_view target_name() const { return name_; }
  // YEvent.path, outermost step first: keys are strings, indexes are sizes.
  std::span<const PathStep> path() const { return path_; }
  // YEvent.keys for a map target; empty for a list target.
  std::span<const MapChange> keys() const { return keys_; }
  // YEvent.delta for an array or text target; empty for a map target.
  std::span<const Any> delta() const { return delta_; }
  // YXmlEvent.childListChanged: an xml target whose children changed; false for other targets.
  bool child_list_changed() const { return child_list_changed_; }
  // The same type as container identity: a deep event reports an xml target's nodeName, which is
  // empty for a fragment or a text, so a reader that wants the container itself asks here.
  std::optional<ID> container_parent() const { return container_parent_; }
  std::string_view container_name() const { return container_name_; }

private:
  friend class Doc;

  // The storage belongs to the document's memory resource, so an Event copies and moves with it.
  explicit Event(std::pmr::memory_resource* memory)
      : name_(memory), container_name_(memory), path_(memory), keys_(memory), delta_(memory) {}

  EventKind kind_ = EventKind::map;
  std::uint32_t type_ref_ = 0;
  std::optional<ID> parent_;
  std::pmr::string name_;
  std::optional<ID> container_parent_;
  std::pmr::string container_name_;
  std::pmr::vector<PathStep> path_;
  std::pmr::vector<MapChange> keys_;
  std::pmr::vector<Any> delta_;
  bool child_list_changed_ = false;
};

// Called once per transaction, with every event under the observed type; Yjs's observeDeep.
using DeepObserver = void (*)(void* context, std::span<const Event> events);
#endif

#if YCPP_FEATURE_XML
// YXmlEvent for a shallow xml observer: an attribute change names the key, a child insert or delete
// sets the flag, and both come with the same key changes and delta a deep event carries.
struct XmlEvent {
  explicit XmlEvent(std::pmr::memory_resource* memory)
      : attributes_changed(memory), keys(memory), delta(memory) {}

  bool child_list_changed = false;
  std::pmr::vector<std::pmr::string> attributes_changed;
  std::pmr::vector<MapChange> keys;
  std::pmr::vector<Any> delta;
};

using XmlObserver = void (*)(void* context, const XmlEvent& event);
#endif

#if YCPP_FEATURE_SUBDOC
// Yjs's 'subdocs' event, as Doc.observe_subdocs reports it: once per transaction, with the documents
// it added, removed and loaded.
struct SubdocsEvent {
  std::vector<std::shared_ptr<Doc>> added;
  std::vector<std::shared_ptr<Doc>> removed;
  std::vector<std::shared_ptr<Doc>> loaded;
};

using SubdocsObserver = void (*)(void* context, const SubdocsEvent& event);
#endif

class Doc {
public:
  // `gc` mirrors Yjs doc.gc: deleted content is thrown away on transaction cleanup, and deleted
  // items whose own parent was thrown away become GC structs.
  explicit Doc(std::uint64_t client_id, bool gc = true,
               std::pmr::memory_resource* memory = std::pmr::new_delete_resource());

  // A document can move, and the handles it handed out follow it: they reach it through its
  // lifetime block, which the move retargets.
  Doc(const Doc&) = delete;
  Doc& operator=(const Doc&) = delete;
  Doc(Doc&& other) noexcept;
  Doc& operator=(Doc&& other) noexcept;
  ~Doc();

  std::uint64_t client_id() const { return client_id_; }
  bool gc() const { return gc_; }
  std::pmr::memory_resource* memory() const { return memory_; }

  // The root map named `root_name`, created on first use.
  MapRef map(std::string_view root_name);

  std::expected<void, Error> apply_update(std::span<const byte> update);

  // Update encoding v2 (yjs UpdateEncoderV2 / UpdateDecoderV2): the same document, with the clock,
  // key and length streams run-length encoded. `origin` is what observers see while the apply runs.
  std::expected<void, Error> apply_update_v2(std::span<const byte> update,
                                             const Any& origin = Any{std::nullptr_t{}});

  StateVector state_vector() const;

  // The struct behind an id, read-only: a caller that already holds an id (from a relative position
  // or an event) can read what it holds. Null for a clock that is not in the store.
  const Item* item_at(ID id) const { return store_.item_at(id); }

  // yjs snapshot(doc): this document's delete set and state vector, in one value. Defined in
  // src/snapshot.cpp, so a build without the snapshot API does not pay for it.
  Snapshot snapshot() const;

  std::vector<byte> encode_state_as_update(const StateVector& state = StateVector{}) const;

  // The same bytes straight into a caller's encoder, so a binding need not copy the result again.
  void encode_state_as_update(Encoder& encoder,
                              const StateVector& state = StateVector{}) const;

  std::vector<byte> encode_state_as_update_v2(const StateVector& state = StateVector{}) const;

  // Every root type the document knows: one written here, or one first seen in an update.
  std::vector<std::string> root_names() const;

  // The same roots, each with the type tag (*_ref) it was given when it was named.
  std::vector<std::pair<std::string, std::uint32_t>> root_types() const;

  // A group of writes that becomes one transaction: one update and one event batch, as Yjs
  // transact. A guard opened inside another joins it; destroying the outer guard commits.
  class TransactionGuard {
  public:
    TransactionGuard() = default;
    TransactionGuard(TransactionGuard&& other) noexcept : lifetime_(std::move(other.lifetime_)) {}
    TransactionGuard& operator=(TransactionGuard&& other) noexcept;
    TransactionGuard(const TransactionGuard&) = delete;
    TransactionGuard& operator=(const TransactionGuard&) = delete;
    ~TransactionGuard();

    void commit();
    bool active() const { return !lifetime_.expired(); }

  private:
    friend class Doc;
    explicit TransactionGuard(std::weak_ptr<DocLifetime> lifetime)
        : lifetime_(std::move(lifetime)) {}

    // Weak, like a Connection: a guard outliving its document commits nothing.
    std::weak_ptr<DocLifetime> lifetime_;
  };

  TransactionGuard transact(const Any& origin = Any{std::nullptr_t{}});

  // An origin every local transaction carries until it is cleared, for a caller that holds a group
  // open across several writes of its own (the Python transaction block). Null clears it. Yjs reads
  // the origin from the one transaction that wraps the group; this document commits each write on
  // its own, so the group has to hand its origin to each of them.
  void set_local_origin(const Any& origin);

  // What Yjs calls transaction.origin, while an observer callback runs; undefined otherwise.
  const Any& origin() const;

  // Current values of a root map as JSON with sorted keys, matching Y.Map.toJSON(). Content this
  // build cannot read yet renders as an empty object.
  std::string to_json(std::string_view root) const;

  // The list helpers of yjs AbstractType: the core the text type of phase 3 is built on. `parent`
  // names a type item (its children) and `name` a root type; positions are in list elements, which
  // for text are UTF-16 code units. insert and erase return false when the range is out of bounds.
  std::size_t sequence_length(std::optional<ID> parent, std::string_view name) const;
  bool sequence_insert(std::optional<ID> parent, std::string_view name, std::size_t index,
                       std::span<const Any> values);
  bool sequence_erase(std::optional<ID> parent, std::string_view name, std::size_t index,
                      std::size_t length);
  std::optional<Any> sequence_get(std::optional<ID> parent, std::string_view name,
                                  std::size_t index) const;
  // Negative positions count from the end, as JavaScript's slice does.
  std::vector<Any> sequence_slice(std::optional<ID> parent, std::string_view name,
                                  std::ptrdiff_t start, std::ptrdiff_t end) const;

  Connection on_update(UpdateHandler handler, void* context = nullptr);

  // The shared text type: yjs/src/types/YText.js. Positions are UTF-16 code units. Built only when
  // the `text` feature is on (it is by default).
  TextRef text(std::string_view root_name);

  // The shared array type: yjs/src/types/YArray.js. Built only when the `array` feature is on.
  ArrayRef array(std::string_view root_name);

  // Handles for a type a caller already knows the place of: a nested type by the item that holds it,
  // a root type by name. A binding gets exactly that pair from an event target.
  MapRef map_handle(std::optional<ID> parent, std::string_view name);
  ArrayRef array_handle(std::optional<ID> parent, std::string_view name);
  TextRef text_handle(std::optional<ID> parent, std::string_view name);

#if YCPP_FEATURE_XML
  // yjs/src/types/YXmlFragment.js: the root fragment behind Yjs's getXmlFragment.
  XmlFragmentRef xml_fragment(std::string_view root_name);
  XmlFragmentRef xml_fragment_handle(std::optional<ID> parent, std::string_view name);
  XmlElementRef xml_element_handle(std::optional<ID> parent, std::string_view name);
  XmlTextRef xml_text_handle(std::optional<ID> parent, std::string_view name);

  // The shared-type ref an item holds, so a caller can tell an element from a text or a fragment.
  std::uint32_t type_ref_of(const ID& item) const { return xml_kind_of(item); }
#endif

#if YCPP_FEATURE_SUBDOC
  // yjs/src/utils/Doc.js: a document stored in a map or an array is a subdocument of that parent.
  std::string_view guid() const { return guid_; }
  void set_guid(std::string_view guid);
  bool should_load() const { return should_load_; }
  void set_should_load(bool should_load) { should_load_ = should_load; }
  bool auto_load() const { return auto_load_; }
  void set_auto_load(bool auto_load) { auto_load_ = auto_load; }
  bool is_destroyed() const { return destroyed_; }
  std::optional<ID> parent_item() const { return parent_item_; }
  // True when `other` is this document or sits somewhere below it. Storing a document inside its own
  // subtree would make the parent links a shared_ptr cycle, which Yjs never hits because it keys on
  // object identity and leaves the cycle to its own GC; ycpp refuses the store instead.
  bool is_ancestor_of(const Doc& other) const;

  // The client id a subdocument decoded from the wire carries until its parent adopts it, when it
  // takes the parent's own id (Yjs: subdoc.clientID = doc.clientID). Derived from this document's id
  // and a per-document counter, so two subdocuments never share one whatever their guids, and no
  // process-wide state is involved.
  std::uint64_t next_subdoc_client_id();

  // load() marks this document as wanted, and tells the parent once; a document that was never
  // stored has no parent to tell.
  void load();
  // destroy() detaches this document from its parent, which keeps a fresh document in its entry.
  void destroy();
  std::vector<std::shared_ptr<Doc>> get_subdocs() const;
  std::vector<std::string> get_subdoc_guids() const;
  Connection observe_subdocs(SubdocsObserver observer, void* context = nullptr);
#endif

  // createRelativePositionFromTypeIndex: a position in a list that later edits carry along.
#if YCPP_FEATURE_TEXT || YCPP_FEATURE_ARRAY
  std::optional<RelativePosition> relative_position(std::optional<ID> parent,
                                                    std::string_view name, std::size_t index,
                                                    std::int32_t assoc = 0) const;

  // createAbsolutePositionFromRelativePosition, against this document's current state.
  std::optional<AbsolutePosition> absolute_position(const RelativePosition& position,
                                                    bool follow_undone = true) const;
#endif

private:
  // A position already walked to: Yjs ArraySearchMarker. An id rather than a slot, because a merge
  // frees the slot on its right and the marker would then point at a released struct.
  struct SequenceMarker {
    std::optional<ID> item;
    std::uint32_t index = 0;
    std::uint64_t timestamp = 0;
    // Where `item` was last found. A marker keeps the id because a merge frees the struct it names's
    // neighbour, but the slot makes the per-change repair a load instead of a store search.
    mutable Slot slot = no_slot;
  };

  // Where a search landed: the item that starts the position, and the index that item starts at.
  struct MarkerPosition {
    Slot item = no_slot;
    std::uint32_t index = 0;
  };

  // An item list: a root type, or the children of a type item. A map keeps one entry per key
  // pointing at the last item written for that key.
  struct Container {
    std::optional<ID> parent;
    // A view into the document's key pool: a nested type's name is stored once, never per item.
    std::string_view name;
    Slot start = no_slot;
    KeyIndex keys;
    // Live keys, i.e. Yjs type._map: the entries whose current item is not deleted. Kept as items
    // come and go so reading a map's size is a load, not a walk over every key it ever held.
    std::uint32_t key_count = 0;
    // Clock units the list holds: Yjs type._length, kept up to date as items come and go.
    std::uint32_t length = 0;
    // Positions already walked to, so typing does not re-walk from the head every keystroke.
    mutable std::pmr::vector<SequenceMarker> markers;
    // Yjs type._hasFormatting: whether a format item was ever integrated here. Only such a list can
    // hold redundant formatting that a remote transaction has to clean up.
    bool has_formatting = false;
    // The type of the container: array_ref, map_ref or text_ref. A root type learns it from the
    // accessor that named it, a nested one from the ContentType item that holds it.
    std::uint32_t type_ref = 0;
  };

  struct Observer {
    std::uint64_t id = 0;
    UpdateHandler handler = nullptr;
    void* context = nullptr;
  };

  // What take_struct did with one incoming struct.
  enum class Take { integrated, known, pending };

  // One key a transaction touched. Yjs keeps the same set per type in transaction.changed.
  struct KeyChange {
    std::optional<ID> parent;
    std::pmr::string name;
    std::pmr::string key;
  };

  struct MapObserverEntry {
    std::uint64_t id = 0;
    std::optional<ID> parent;
    std::pmr::string name;
    MapObserver handler = nullptr;
    void* context = nullptr;
  };

  // One list a transaction touched, so its text and array observers can be handed a delta. Yjs keeps
  // the same set in transaction.changed, and text and array containers share the machinery.
  struct ListChange {
    std::optional<ID> parent;
    std::pmr::string name;
  };

  // One type a transaction touched, in the order it was first touched: Yjs transaction.changed's
  // insertion order, which decides the order observers are called in.
  struct TypeRef {
    std::optional<ID> parent;
    std::pmr::string name;
  };

  struct TextObserverEntry {
    std::uint64_t id = 0;
    std::optional<ID> parent;
    std::pmr::string name;
    TextObserver handler = nullptr;
    void* context = nullptr;
  };

  struct ArrayObserverEntry {
    std::uint64_t id = 0;
    std::optional<ID> parent;
    std::pmr::string name;
    ArrayObserver handler = nullptr;
    void* context = nullptr;
  };

#if YCPP_FEATURE_DEEP_OBSERVE
  struct DeepObserverEntry {
    std::uint64_t id = 0;
    std::optional<ID> parent;
    std::pmr::string name;
    DeepObserver handler = nullptr;
    void* context = nullptr;
  };
#endif

#if YCPP_FEATURE_XML
  struct XmlObserverEntry {
    std::uint64_t id = 0;
    std::optional<ID> parent;
    std::pmr::string name;
    XmlObserver handler = nullptr;
    void* context = nullptr;
  };
#endif

#if YCPP_FEATURE_SUBDOC
  struct SubdocsObserverEntry {
    std::uint64_t id = 0;
    SubdocsObserver handler = nullptr;
    void* context = nullptr;
  };
#endif

  // One transaction's own bookkeeping. Yjs keeps the same three things per transaction; a
  // transaction opened from an observer callback is queued here and cleaned up afterwards.
  struct TransactionState {
    explicit TransactionState(std::pmr::memory_resource* memory, bool local = true)
        : before(memory), changed_keys(memory), changed_lists(memory), changed_types(memory),
          deletes(memory), deleted(memory), origin{}, local(local), touched(memory) {}

    StateVector before;
    std::pmr::vector<KeyChange> changed_keys;
    std::pmr::vector<ListChange> changed_lists;
    std::pmr::vector<TypeRef> changed_types;
    DeleteSet deletes;
    // The structs `deletes` covers, in the order they were deleted. Yjs iterates its delete set in
    // that order and the formatting cleanup is order sensitive, while DeleteSet sorts by client.
    std::pmr::vector<ID> deleted;
    // Whatever the caller of transact() passed, handed back to observers through Doc::origin().
    Any origin;
    // A local transaction is one this document started; a remote one came from an update, and a
    // remote change clears the search markers of every list it touches, as AbstractType does.
    bool local = true;
    // Set when a remote transaction touched a list that has formatting: Yjs then cleans redundant
    // format items up in a transaction of its own (cleanupYTextAfterTransaction).
    bool need_formatting_cleanup = false;
    // Clients a split, delete or integrate touched. Yjs merges whoever changed; a split leaves the
    // client's state alone, so it has to be remembered separately or the halves stay apart.
    std::pmr::vector<ID> touched;
#if YCPP_FEATURE_SUBDOC
    // Yjs transaction.subdocs{Added,Removed,Loaded}: the documents this transaction brings in and
    // takes out, reported once when it commits.
    std::vector<std::shared_ptr<Doc>> subdocs_added;
    std::vector<std::shared_ptr<Doc>> subdocs_removed;
    std::vector<std::shared_ptr<Doc>> subdocs_loaded;
#endif
  };
  using StatePointer = std::unique_ptr<TransactionState>;

  friend class Connection;
  friend class ArrayRef;
  friend class MapRef;
  friend class TextRef;
  friend class XmlFragmentRef;
  friend class XmlElementRef;
  friend class XmlTextRef;
  friend class XmlHookRef;
  friend class XmlNodeRef;
  friend class UndoManager;
  friend std::expected<void, Error> create_doc_from_snapshot(const Doc&, const Snapshot&, Doc&);

  Container& container_root(std::string_view name);
  Container& container_item(ID parent);
  Container* find_container(std::optional<ID> parent, std::string_view name);
  const Container* find_container(std::optional<ID> parent, std::string_view name) const;
  const Container* find_root(std::string_view name) const;
  void add_container(std::optional<ID> parent, std::string_view name);
  void set_key(Container& box, std::string_view key, ID id);
  std::optional<Slot> key_head(const Container& box, std::string_view key) const;

  // The list machinery: Yjs typeList* plus the ArraySearchMarker bookkeeping in AbstractType.js.
  Container& sequence_container(std::optional<ID> parent, std::string_view name);
  // The item an insert at `index` goes after, splitting the item the index falls inside.
  Slot sequence_position(Container& box, std::uint32_t index);
  // The element a reader sees at `index`: the item holding it and the offset inside that item (a
  // ContentAny holds several elements, a nested type exactly one).
  struct SequenceElement {
    const Item* item = nullptr;
    std::uint32_t offset = 0;
  };
  std::optional<SequenceElement> sequence_element(std::optional<ID> parent, std::string_view name,
                                                 std::size_t index) const;
  // typeListInsertGenerics with a ContentType: the typed element's id, or nothing when the index is
  // past the end. `node_name` is the xml element's name or the hook's name; empty for other types.
  std::optional<ID> insert_type(Container& box, std::size_t index, std::uint32_t type_ref,
                                std::string_view node_name = {});
  // The same insert for any content, so an xml node and a subdocument reuse the list primitive
  // without the array feature compiled in.
  std::optional<ID> insert_content(Container& box, std::size_t index, Content content);
  const Container* find_sequence(std::optional<ID> parent, std::string_view name) const;
  std::optional<MarkerPosition> find_marker(const Container& box, std::uint32_t index) const;
  const Item* marker_item(const SequenceMarker& marker) const;
  void mark_position(const Container& box, std::optional<ID> item, std::uint32_t index) const;
  void overwrite_marker(SequenceMarker& marker, std::optional<ID> item, std::uint32_t index) const;
  bool marker_taken(const Container& box, std::optional<ID> item, const SequenceMarker* skip) const;
  void update_marker_changes(const Container& box, std::uint32_t index, std::int64_t delta) const;
  bool insert_after(Container& box, Slot reference, std::span<const Any> values);
  void erase_into(Container& box, std::uint32_t index, std::uint32_t length);
  void adjust_length(const Item& item, std::int64_t delta);
  std::optional<Any> content_element(const Content& content, std::uint32_t offset) const;

  std::optional<std::uint64_t> missing_client(const Item& item) const;
  // The first clock the document is missing for one of the item's origins.
  std::optional<ID> missing_id(const Item& item) const;
  std::optional<Slot> split_at(ID id);
  std::optional<Slot> clean_end(ID id);
  Slot integrate(Item item);
  void adopt_keys(Item& item);
  void adopt_keys(Struct& value);
  Slot integrate_gc(Item item);
  bool delete_range(ID id, std::uint32_t len);
  const DeleteSet& deletes() const;
  void invalidate_deletes() const;

  // The redone table: a sorted (undone id -> redone id) map, empty until an undo manager redid
  // something. follow_redone is Yjs followRedone: the item a chain of redo links lands on, and the
  // offset of the queried clock inside it.
  struct RedoneWalk {
    const Item* item = nullptr;
    std::uint32_t diff = 0;
  };
  const ID* redone_of(ID id) const;
  void set_redone(ID id, ID target);
  void forget_redone(ID id);
  RedoneWalk follow_redone(ID id) const;
  bool delete_span(ID id, std::uint32_t len,
                   std::pmr::vector<std::pair<ID, std::uint32_t>>& pending);
  void collect_children(ID parent, std::pmr::vector<ID>& ids);
  void append_children(ID parent, std::pmr::vector<std::pair<ID, std::uint32_t>>& pending);
  void clear_container(ID parent);
  void collect_garbage(const DeleteSet& deletes);
  void gc_item(ID id, bool parent_gc);
  void gc_children(ID parent);
  void merge_structs(const TransactionState& state);
  void merge_delete_ranges(const DeleteSet& deletes);
  void merge_state_ranges(const StateVector& before);
  void merge_touched(const std::pmr::vector<ID>& touched);
  void note_touched(ID id);
  std::size_t merge_with_lefts(StructStore::ClientStructs& block, std::size_t position);
  bool mergeable(Slot left, Slot right) const;
  void merge_into(Slot left, Slot right);
  bool merge_content(Content& left, Content& right);
  void reserve_content(Content& target, std::uint64_t added);
  Take take_struct(Struct& value);
  // applyUpdate, once with a v1 decoder and once with a v2 one: the body is shared.
  template <class Codec>
  std::expected<void, Error> apply_streamed(std::span<const byte> update);
  // The pending structs as the encoder needs them: sorted by client and clock, with a struct a later
  // update covers whole dropped and one it covers partly trimmed, which is what mergeUpdatesV2 does.
  std::pmr::vector<Struct> canonical_pending() const;
  // The same merge without the Skip fillers: what yjs integrates when it re-applies its pending
  // update, which it only does once a missing clock is known.
  std::pmr::vector<Struct> merged_pending() const;
  bool apply_pending();
  // One dependency-ordered pass over the pending structs: a struct whose origin is itself pending
  // waits for that struct instead of for the next pass over the whole list.
  bool resolve_pending_structs();
  // The pending struct whose clocks cover `missing`, or nullopt when it is not in the pending list.
  std::optional<std::size_t> blocking_struct(ID missing) const;
  // The ids the pending structs wait on, as Yjs keeps them in pendingStructs.missing: ycpp retries
  // its pending list only once one of those clocks has arrived, because a retry that cannot land
  // must not walk the list again.
  void refresh_missing();
  // The waits a struct that could not land had when it arrived, taken before this apply moved any
  // state, so a need the same update satisfied is retried right away.
  void note_missing(std::span<const ID> waits);
  // Sorted by client, keeping the lowest recorded clock per client.
  void prune_missing();
  bool pending_ready() const;
  // The id a struct cannot land without: a missing origin or parent's id, or the clock of its own
  // client when it landed ahead of the structs before it.
  ID waiting_id(const Struct& value) const;
  bool apply_pending_deletes();
  void notify(std::span<const byte> update);
  void remove_observer(std::uint64_t id);

  // A local struct must end at or below 2^32 - 1, the largest clock the wire can carry. A peer can
  // fill our client's clock by sending structs under our id, so every local write asks first.
  bool clock_room(std::uint64_t length) const;
  bool local_set(std::optional<ID> parent, std::string_view name, std::string_view key,
                 Content content);
  void local_erase(std::optional<ID> parent, std::string_view name, std::string_view key);
  void begin_local(bool local = true);
  void finish_local();
  void cancel_local();
  void run_cleanup(TransactionState& state);
  void finish_cleanup(TransactionState& state);
  StatePointer take_state();
  void recycle(StatePointer state);
  DeleteSet& current_deletes();
  std::pmr::vector<KeyChange>& current_keys();
  bool local_transaction() const;
  // True while apply_update is integrating a peer's structs, whatever transaction nesting the
  // caller happens to be in: markers are a cache, and a remote struct may invalidate them.
  bool applying_remote() const { return applying_remote_; }
  bool observer_registered(std::uint64_t id) const;
  void note_key_change(std::optional<ID> parent, std::string_view name, std::string_view key);
  void dispatch_map_changes(const TransactionState& state);
#if YCPP_FEATURE_DEEP_OBSERVE
  void dispatch_deep_changes(const TransactionState& state);
#endif
  void note_type_change(std::optional<ID> parent, std::string_view name);
  std::pmr::vector<MapChange> map_changes(const TransactionState& state, std::optional<ID> parent,
                                          std::string_view name) const;
  std::uint32_t type_ref_of(std::optional<ID> parent, std::string_view name) const;
#if YCPP_FEATURE_DEEP_OBSERVE
  // YEvent.path: the key or index of every type between `from` and `target`, outermost first.
  // Nothing when `target` is not `from` or one of its descendants.
  std::optional<std::pmr::vector<PathStep>> path_between(std::optional<ID> from_parent,
                                                         std::string_view from_name,
                                                         std::optional<ID> target_parent,
                                                         std::string_view target_name) const;
#endif
  std::uint64_t add_map_observer(std::optional<ID> parent, std::string_view name,
                                 MapObserver handler, void* context);
#if YCPP_FEATURE_DEEP_OBSERVE
  std::uint64_t add_deep_observer(std::optional<ID> parent, std::string_view name,
                                  DeepObserver handler, void* context);
#endif
#if YCPP_FEATURE_XML
  std::uint64_t add_xml_observer(std::optional<ID> parent, std::string_view name,
                                 XmlObserver handler, void* context);
  void dispatch_xml_changes(const TransactionState& state);
  // One xml node as a reader reaches it: which container holds its children, and which xml type it
  // is. A nested node's children live under the node's own item.
  struct XmlSpot {
    std::optional<ID> parent;
    std::pmr::string name;
  };
  std::optional<XmlSpot> xml_spot(ID item) const;
  std::uint32_t xml_kind_of(ID item) const;
  std::optional<ID> xml_insert(std::optional<ID> parent, std::string_view name, std::size_t index,
                               std::uint32_t type_ref, std::string_view node_name);
  std::optional<ID> xml_child(std::optional<ID> parent, std::string_view name,
                              std::size_t index) const;
  std::optional<std::size_t> xml_index(ID item) const;
  // Yjs rendering: XmlFragment.toString / XmlElement.toString / XmlText.toString, recursing through
  // children until max_any_depth so a hostile document cannot nest without bound.
  std::string xml_render(std::optional<ID> parent, std::string_view name, std::uint32_t type_ref,
                         std::uint32_t depth) const;
  std::string xml_node_render(ID item, std::uint32_t depth) const;
  std::string xml_children(const Container* box, std::uint32_t depth) const;
  std::string xml_name(ID item) const;
#endif
#if YCPP_FEATURE_SUBDOC
  std::uint64_t add_subdocs_observer(SubdocsObserver handler, void* context);
  // The subdocs bookkeeping of ContentDoc.integrate and ContentDoc.delete, and the event
  // Transaction cleanup fires once per transaction.
  void note_subdoc_added(const std::shared_ptr<Doc>& doc);
  void note_subdoc_removed(const std::shared_ptr<Doc>& doc);
  void note_subdoc_loaded(const std::shared_ptr<Doc>& doc);
  void dispatch_subdocs(TransactionState& state);
  // A subdoc's parent item is gone when the item was deleted or no longer holds this document.
  bool subdoc_parent_gone(const Doc& subdoc) const;
  std::shared_ptr<Doc> subdoc_at(ID item) const;
  // Yjs ContentDoc.delete: the entry keeps a document, a fresh one when its own handle goes away.
  void detach_subdoc(ID item, const Doc* self);
#endif
  std::pmr::vector<ListChange>& current_lists();
  TransactionState& current_state();
  void note_list_change(std::optional<ID> parent, std::string_view name);
  // One seam per optional type: the core calls these unconditionally, and a build without the type
  // gets a no-op here instead of an #if at every call site.
  // Yjs cleanupYTextAfterTransaction: drop the format items a remote transaction left redundant. It
  // is not behind YCPP_FEATURE_TEXT because pruning is part of relaying a document: without it a peer
  // re-emits state bytes that differ from the Yjs peers it shares updates with.
  void cleanup_text_after_transaction(const TransactionState& state);
#if YCPP_FEATURE_TEXT
  void dispatch_text_changes(const TransactionState& state);
  std::string text_value(std::optional<ID> parent, std::string_view name) const;
#else
  void dispatch_text_changes(const TransactionState&) {}
  std::string text_value(std::optional<ID>, std::string_view) const { return std::string{}; }
#endif
#if YCPP_FEATURE_ARRAY
  void dispatch_array_changes(const TransactionState& state);
  Any array_any(std::optional<ID> parent, std::string_view name, std::uint32_t depth) const;
#else
  void dispatch_array_changes(const TransactionState&) {}
  Any array_any(std::optional<ID>, std::string_view, std::uint32_t) const {
    return Any{AnyArray{std::pmr::vector<Any>(memory_)}};
  }
#endif
  std::uint64_t add_text_observer(std::optional<ID> parent, std::string_view name,
                                  TextObserver handler, void* context);
  std::uint64_t add_array_observer(std::optional<ID> parent, std::string_view name,
                                   ArrayObserver handler, void* context);
  std::optional<Any> content_any(const Content& content) const;
  std::optional<Any> item_any(const Item& item, std::uint32_t depth = 0) const;
  Any container_any(std::optional<ID> parent, std::string_view name, std::uint32_t depth) const;
  Any container_value(std::optional<ID> parent, std::string_view name, std::uint32_t type_ref,
                      std::uint32_t depth) const;
  // Frames for the iterative JSON renderer: a nested type would otherwise recurse per level.
  // A key view, not a copy: rendering a 10k-key map must not allocate a string per key.
  struct JsonEntry {
    std::string_view key;
    ID id;
  };

  struct JsonFrame {
    const Container* box = nullptr;
    std::vector<JsonEntry> entries;
    std::size_t index = 0;
  };
  std::vector<JsonEntry> live_entries(const Container& box) const;
  void open_json_frame(std::vector<JsonFrame>& stack, std::string& json, std::optional<ID> parent,
                       std::string_view name) const;
  std::string container_json(std::optional<ID> parent, std::string_view name) const;
  std::string scalar_json(const Item& item) const;

  std::shared_ptr<DocLifetime> lifetime_;
  std::uint64_t client_id_;
  // Counts the wire subdocuments this document has read, so their temporary ids differ.
  std::uint32_t subdoc_serial_ = 0;
  bool gc_;
  std::pmr::memory_resource* memory_;
  StructStore store_;
  // One allocation per container so a container's address survives the index growing: a sequence
  // operation holds a container while integrating into it.
  std::pmr::vector<std::unique_ptr<Container>> containers_;
  // Every key string the document's items name, stored once.
  KeyPool keys_;
  // Which container holds a root name or a type item's children: reaching a nested type by id is a
  // probe, not a scan over every type in the document.
  IndexTable container_table_;
  // The container the last lookup named. Name views are interned, so a repeated lookup of the same
  // container (every map write, every key deletion) matches on the pointer and skips the hashing.
  mutable const Container* last_container_ = nullptr;
  mutable std::optional<ID> last_container_parent_;
  mutable std::string_view last_container_name_;
  std::pmr::vector<Struct> pending_structs_;
  std::pmr::vector<ID> pending_missing_;
  // Yjs Item.redone: the id of the item an undo manager wrote in its place after it was undone,
  // keyed by the undone item's id. Beside the store rather than in Item, which every struct pays
  // for and which an undone item is the only one to use.
  std::pmr::vector<std::pair<ID, ID>> redone_;
  // A full state's delete set is a function of the store, and a sync stream asks for one encoding
  // per update: derive it once and rebuild only when a range of clocks changes its deletedness.
  mutable DeleteSet deletes_cache_;
  mutable bool deletes_valid_ = false;
  // Yjs keeps its pending delete set encoded, so it sorts each client's ranges and merges the ones
  // that touch before they reach the text; a DeleteSet does the same while it is built.
  DeleteSet pending_deletes_;
  // Open transactions, oldest first. A transaction opened from an observer callback is queued and
  // cleaned up once the dispatch that opened it has finished, as Yjs's transaction cleanup queue.
  // Open transactions, oldest first, plus the states of finished ones: a document that writes a
  // million small updates should not allocate four containers per write.
  std::pmr::vector<StatePointer> transactions_;
  std::pmr::vector<StatePointer> state_pool_;
  bool dispatching_ = false;
  // How many begin_local() calls are open: the inner ones join the transaction the outer one opened.
  std::uint32_t local_depth_ = 0;
  // Set by transact() before it opens the transaction the state is copied into. Null, not empty: an
  // empty Any is undefined, and a local write with no origin reports null to observers.
  Any pending_origin_{nullptr};
  // Carried by every local write while a caller holds a group open; see set_local_origin.
  Any local_origin_{nullptr};
  // The origin of the transaction being dispatched, so origin() can answer from an observer.
  const Any* active_origin_ = nullptr;
  // What origin() hands out between transactions. A member, not a function-local static: a static
  // with a destructor registers an atexit hook, and a bare-metal link has no fini array.
  Any no_origin_{nullptr};
  std::pmr::vector<MapObserverEntry> map_observers_;
  std::pmr::vector<TextObserverEntry> text_observers_;
  std::pmr::vector<ArrayObserverEntry> array_observers_;
#if YCPP_FEATURE_DEEP_OBSERVE
  std::pmr::vector<DeepObserverEntry> deep_observers_;
#endif
#if YCPP_FEATURE_XML
  std::pmr::vector<XmlObserverEntry> xml_observers_;
#endif
#if YCPP_FEATURE_SUBDOC
  // The documents stored under this one, in the order they were added: Yjs doc.subdocs.
  std::pmr::vector<std::shared_ptr<Doc>> subdocs_;
  std::pmr::vector<SubdocsObserverEntry> subdocs_observers_;
  std::pmr::string guid_;
  // The item that holds this document in its parent, and how to reach that parent again: cleared on
  // destroy, so a handle to a destroyed subdocument stays safe.
  std::optional<ID> parent_item_;
  std::weak_ptr<DocLifetime> parent_lifetime_;
  bool should_load_ = true;
  bool auto_load_ = false;
  bool destroyed_ = false;
#endif
  std::pmr::vector<Observer> observers_;
  std::uint64_t last_observer_ = 0;
  // Yjs globalSearchMarkerTimestamp: markers are recycled newest-last, so an old one is overwritten
  // first.
  mutable std::uint64_t marker_clock_ = 0;
  // Set while apply_update integrates a peer's structs (see applying_remote()).
  bool applying_remote_ = false;
#if YCPP_FEATURE_UNDO
  // Undo managers watching this document, in registration order. Yjs keeps the same set as
  // afterTransaction listeners; cleanup asks each of them before it collects garbage.
  std::pmr::vector<UndoManager*> undo_managers_;
#endif
};

}
