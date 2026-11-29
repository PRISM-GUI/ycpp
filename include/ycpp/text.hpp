// yjs/src/types/YText.js: the shared text type, on the list core of src/sequence.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <expected>

#include "ycpp/doc.hpp"
#if YCPP_FEATURE_TEXT
#include "ycpp/relative_position.hpp"
#endif

namespace ycpp {

// Rich text: a sequence of characters and embeds carrying formatting attributes, shared like the
// rest of the document. Positions are UTF-16 code units, the units Yjs itself counts in.

// One visible run of a text: a string's characters, an embed's value, or the item that holds an
// embedded shared type, with the attributes in force over it. to_delta drops the item id of an
// embedded type, and a caller that hands out handles to those nodes needs it.
struct TextRun {
  std::string text;
  std::optional<Any> insert;
  std::optional<ID> type;
  std::uint32_t type_ref = 0;
  AnyMap attributes;
  // The item this run starts at, which a snapshot walk needs to tell two runs of one character apart.
  ID id;
};

// A handle to a text. It reaches its document through the document's lifetime block: it follows a
// moved Doc, and a handle whose Doc is gone is inert.
class TextRef {
public:
  TextRef() = default;

  bool connected() const { return doc() != nullptr; }

  // The container this text lives in, the way an undo manager scope names it; see MapRef.
  std::optional<ID> scope_parent() const { return parent_; }
  std::string_view scope_name() const { return name_; }

  // UTF-16 code units a reader sees.
  std::size_t length() const;

  std::string to_string() const;

  // A Quill delta as Yjs's YText.toDelta produces it: {insert}, {retain, attributes} and {delete}.
  std::vector<Any> to_delta() const;

  // YText.toDelta with the snapshot arguments: the text as it was at `snapshot`, and, given
  // `prev_snapshot`, what changed between the two, with a ychange attribute marking each added or
  // removed run. It splits the structs a snapshot ends inside, so it is not const. `compute_ychange`
  // builds the ychange attribute Yjs asks a caller for; empty, the marks are {type: "added"} and
  // {type: "removed"}. Null pointers mean "now", so both null is to_delta().
  std::vector<Any> to_delta(const Snapshot* snapshot, const Snapshot* prev_snapshot,
                            std::function<Any(std::string_view, ID)> compute_ychange = {});

  // The same walk, one entry per run, keeping the item id of an embedded shared type.
  std::vector<TextRun> runs() const;

  // runs() at a snapshot, with the same ychange transitions to_delta() reports; each run carries the
  // id of its first item.
  std::vector<TextRun> runs(const Snapshot* snapshot, const Snapshot* prev_snapshot);

  // typeListInsertGenerics with a type instance: writes an unformatted shared type into the text
  // and returns the item that holds it, so a caller can hand out a handle to the new node.
  std::optional<ID> insert_type(std::size_t index, std::uint32_t type_ref,
                                std::string_view node_name);

  // YText.insertEmbed with a shared type: the type lands as one embedded element of the text.
  MapRef insert_map(std::size_t index);
  TextRef insert_text(std::size_t index);
  ArrayRef insert_array(std::size_t index);

  // The shared type embedded at `index`, as typeListGet reads it; empty for text or a plain embed.
  MapRef child_map(std::size_t index) const;
  TextRef child_text(std::size_t index) const;
  ArrayRef child_array(std::size_t index) const;

  // An insert with no attributes inherits the ones in force at `index`; one given a map, even an
  // empty one, replaces them and so turns off every attribute the map leaves out. Any{nullptr} is
  // JavaScript's null. Positions past the end are clamped, as Yjs does. YText.insertEmbed passes
  // `attributes || {}`, so an embed never inherits the run's formatting.
  std::expected<void, Error> insert(std::size_t index, std::string_view text);
  std::expected<void, Error> insert(std::size_t index, std::string_view text,
                                    const AnyMap& attributes);
  std::expected<void, Error> insert_embed(std::size_t index, const Any& embed);
  std::expected<void, Error> insert_embed(std::size_t index, const Any& embed,
                                         const AnyMap& attributes);
  void erase(std::size_t index, std::size_t length);
  std::expected<void, Error> format(std::size_t index, std::size_t length,
                                   const AnyMap& attributes = {});
  std::expected<void, Error> apply_delta(std::span<const Any> delta, bool sanitize = true);

  // Yjs cleanupYTextFormatting: drops formatting that no longer says anything. Returns the count.
  std::size_t cleanup_formatting();

  // One call per transaction that changed this text, with that transaction's delta.
  Connection observe(TextObserver observer, void* context = nullptr);

  // observeDeep: one call per transaction, with every event under this text.
#if YCPP_FEATURE_DEEP_OBSERVE
  Connection observe_deep(DeepObserver observer, void* context = nullptr);
#endif

#if YCPP_FEATURE_TEXT
  // YText.sticky_index: the position at `index`, in a form later edits carry along.
  std::optional<RelativePosition> sticky_index(std::size_t index, std::int32_t assoc = 0) const;
#endif

  bool same_as(const TextRef& other) const;

private:
  friend class Doc;
  friend class ArrayRef;
  friend class MapRef;
  friend class XmlTextRef;

  TextRef(std::shared_ptr<DocLifetime> lifetime, std::optional<ID> parent,
          std::string_view name);

  // A position in the text: Yjs ItemTextListPosition. Items are arena slots: a split appends the
  // right half, so a slot never moves.
  struct Pos {
    Slot left = no_slot;
    Slot right = no_slot;
    std::uint32_t index = 0;
    AnyMap attributes;
  };

  Doc::Container& box() const;
  std::optional<ID> tail_of(std::optional<ID> left) const;
  Slot emit(Doc::Container& box, Slot left, std::optional<ID> right, Content content) const;
  void forward(Pos& pos) const;
  void advance(Pos& pos, std::uint32_t count) const;
  Pos position(Doc::Container& box, std::uint32_t index, bool use_marker) const;
  std::optional<std::pair<ID, std::uint32_t>> embedded_type(std::size_t index) const;
  void attributes_before(Pos& pos) const;
  void style(Doc::Container& box, Pos& pos, const AnyMap& attributes, AnyMap& negated) const;
  void restore(Doc::Container& box, Pos& pos, AnyMap& negated) const;
  void write(Doc::Container& box, Pos& pos, Content content, const AnyMap* attributes) const;
  std::expected<void, Error> insert_text(std::size_t index, std::string_view text,
                                         const AnyMap* attributes);
  std::expected<void, Error> insert_content(std::size_t index, Content content,
                                            const AnyMap* attributes);
  void rewrite(Doc::Container& box, Pos& pos, std::uint32_t length,
               const AnyMap& attributes) const;
  void remove(Doc::Container& box, Pos& pos, std::uint32_t length) const;
  std::size_t tidy(Slot start, Slot current, const AnyMap& start_attributes,
                   AnyMap& current_attributes) const;
  // The two Yjs cleanup passes without a transaction of their own, so Doc can run them inside the
  // one cleanupYTextAfterTransaction opens.
  std::size_t formatting_pass();
  std::size_t contextless_pass(Slot item);

  static std::vector<Any> delta(Doc& doc, const Doc::Container& box, const StateVector& before,
                                const DeleteSet& deletes);

  // Yjs splitSnapshotAffectedStructs: makes every struct the snapshot's state vector or delete set
  // ends inside its own item, so is_visible answers for whole items.
  static void split_snapshot_affected_structs(Doc& doc, const Snapshot& snapshot);

  // The one walk to_delta(snapshot, ...) and runs(snapshot, ...) share: Yjs's toDelta body, one run
  // per operation it would emit, with the ychange marks built by `compute_ychange` or the default.
  std::vector<TextRun> snapshot_runs(const Snapshot* snapshot, const Snapshot* prev_snapshot,
                                     const std::function<Any(std::string_view, ID)>& compute_ychange);

  Doc* doc() const { return lifetime_ != nullptr ? lifetime_->doc : nullptr; }

  std::shared_ptr<DocLifetime> lifetime_;
  std::optional<ID> parent_;
  std::pmr::string name_;
};

}
