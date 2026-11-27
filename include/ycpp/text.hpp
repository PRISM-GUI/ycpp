// yjs/src/types/YText.js: the shared text type, on the list core of src/sequence.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <expected>

#include "ycpp/doc.hpp"

namespace ycpp {

// Rich text: a sequence of characters and embeds carrying formatting attributes, shared like the
// rest of the document. Positions are UTF-16 code units, the units Yjs itself counts in.
// A handle to a text; it does not outlive its Doc (a Connection does, and is safe).
class TextRef {
public:
  TextRef() = default;

  bool connected() const { return doc_ != nullptr; }

  // UTF-16 code units a reader sees.
  std::size_t length() const;

  std::string to_string() const;

  // A Quill delta as Yjs's YText.toDelta produces it: {insert}, {retain, attributes} and {delete}.
  std::vector<Any> to_delta() const;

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

  bool same_as(const TextRef& other) const;

private:
  friend class Doc;
  friend class ArrayRef;
  friend class MapRef;

  TextRef(Doc* doc, std::optional<ID> parent, std::string_view name);

  // A position in the text: Yjs ItemTextListPosition. Items are ids, because a split moves structs.
  struct Pos {
    std::optional<ID> left;
    std::optional<ID> right;
    std::uint32_t index = 0;
    AnyMap attributes;
  };

  Doc::Container& box() const;
  std::optional<ID> tail_of(std::optional<ID> left) const;
  std::optional<ID> emit(Doc::Container& box, std::optional<ID> left, std::optional<ID> right,
                         Content content) const;
  void forward(Pos& pos) const;
  void advance(Pos& pos, std::uint32_t count) const;
  Pos position(Doc::Container& box, std::uint32_t index, bool use_marker) const;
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
  std::size_t tidy(std::optional<ID> start, std::optional<ID> current,
                   const AnyMap& start_attributes, AnyMap& current_attributes) const;
  // The two Yjs cleanup passes without a transaction of their own, so Doc can run them inside the
  // one cleanupYTextAfterTransaction opens.
  std::size_t formatting_pass();
  std::size_t contextless_pass(std::optional<ID> item);

  static std::vector<Any> delta(Doc& doc, const Doc::Container& box, const StateVector& before,
                                const DeleteSet& deletes);

  Doc* doc_ = nullptr;
  std::optional<ID> parent_;
  std::pmr::string name_;
};

}
