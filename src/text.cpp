// yjs/src/types/YText.js: the rich-text type, on the list core of src/sequence.cpp.
#include "ycpp/text.hpp"

#include "ycpp/encoding.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <string_view>
#include <utility>

#include "ycpp/content.hpp"
#include "ycpp/item.hpp"
#include "ycpp/store.hpp"
#include "ycpp/utf8.hpp"

namespace ycpp {

namespace {

// A position is a clock offset, and a caller's size_t can be past what any document can hold. Yjs
// clamps such a position to the end of the text; clamping here does the same in one place.
std::uint32_t clamp_position(std::size_t value) {
  constexpr std::size_t ceiling = std::numeric_limits<std::uint32_t>::max();
  return static_cast<std::uint32_t>(value < ceiling ? value : ceiling);
}

// Attribute keys and values are written as strings and Anys, so both have to survive a reload.
std::optional<Error> attributes_check(const AnyMap& attributes) {
  for (const auto& entry : attributes.entries) {
    if (!utf8::is_valid(entry.first)) {
      return Error::malformed;
    }
    if (const auto problem = any_writable(entry.second, max_any_depth)) {
      return problem;
    }
  }
  return std::nullopt;
}


ID tail_id(ID start, std::uint32_t length) {
  if (length <= 1) {
    return start;
  }
  return ID{start.client, static_cast<std::uint32_t>(start.clock + length - 1)};
}

AnyMap map_with(std::pmr::memory_resource* memory) {
  return AnyMap{std::pmr::vector<std::pair<std::pmr::string, Any>>(memory)};
}

const Any* attr_get(const AnyMap& attributes, std::string_view key) {
  for (const auto& entry : attributes.entries) {
    if (entry.first == key) {
      return &entry.second;
    }
  }
  return nullptr;
}

void attr_set(AnyMap& attributes, std::string_view key, const Any& value,
              std::pmr::memory_resource* memory) {
  for (auto& entry : attributes.entries) {
    if (entry.first == key) {
      entry.second = value;
      return;
    }
  }
  attributes.entries.emplace_back(std::pmr::string(key, memory), value);
}

void attr_erase(AnyMap& attributes, std::string_view key) {
  const auto found = std::find_if(attributes.entries.begin(), attributes.entries.end(),
                                  [key](const auto& entry) { return entry.first == key; });
  if (found != attributes.entries.end()) {
    attributes.entries.erase(found);
  }
}

// Yjs reads a missing attribute as null, and null as "no attribute"; both compare equal.
bool same_attr(const AnyMap& attributes, std::string_view key, const Any& value) {
  const Any* found = attr_get(attributes, key);
  if (found == nullptr) {
    return value.kind() == AnyKind::null;
  }
  return *found == value;
}

bool is_format(const Content& content) {
  return content_kind(content) == ContentKind::format;
}

bool countable(const Item& item) { return !item.deleted && content_countable(item.content); }

}

TextRef::TextRef(Doc* doc, std::optional<ID> parent, std::string_view name)
    : doc_(doc), parent_(parent), name_(name, doc->memory_) {}

Doc::Container& TextRef::box() const {
  return parent_.has_value() ? doc_->container_item(*parent_) : doc_->container_root(name_);
}

std::optional<ID> TextRef::tail_of(std::optional<ID> left) const {
  if (!left.has_value()) {
    return std::nullopt;
  }
  const Item* node = doc_->store_.item_at(*left);
  return node == nullptr ? std::nullopt : std::optional<ID>(tail_id(*left, content_length(node->content)));
}

std::optional<ID> TextRef::emit(Doc::Container& container, std::optional<ID> left,
                                std::optional<ID> right, Content content) const {
  Item item{};
  item.id = ID{doc_->client_id_, doc_->store_.state_of(doc_->client_id_)};
  item.origin = tail_of(left);
  item.right_origin = right;
  item.parent = container.parent.has_value() ? Parent{ParentItem{*container.parent}}
                                             : Parent{ParentKey{container.name}};
  item.content = std::move(content);
  const ID id = item.id;
  doc_->integrate(std::move(item));
  return id;
}

void TextRef::forward(Pos& pos) const {
  if (!pos.right.has_value()) {
    return;
  }
  const ID id = *pos.right;
  const Item* node = doc_->store_.item_at(id);
  if (node == nullptr) {
    pos.right.reset();
    return;
  }
  if (is_format(node->content)) {
    if (!node->deleted) {
      const ContentFormat* format = as_format(node->content);
      if (format != nullptr) {
        if (format->value.kind() == AnyKind::null) {
          attr_erase(pos.attributes, format->key);
        } else {
          attr_set(pos.attributes, format->key, format->value, doc_->memory_);
        }
      }
    }
  } else if (!node->deleted) {
    pos.index += content_length(node->content);
  }
  pos.left = id;
  node = doc_->store_.item_at(id);
  pos.right = node == nullptr ? std::nullopt : node->right;
}

void TextRef::advance(Pos& pos, std::uint32_t count) const {
  while (pos.right.has_value() && count > 0) {
    const ID id = *pos.right;
    const Item* node = doc_->store_.item_at(id);
    if (node == nullptr) {
      pos.right.reset();
      return;
    }
    if (is_format(node->content)) {
      if (!node->deleted && as_format(node->content) != nullptr) {
        const ContentFormat* format = as_format(node->content);
        if (format->value.kind() == AnyKind::null) {
          attr_erase(pos.attributes, format->key);
        } else {
          attr_set(pos.attributes, format->key, format->value, doc_->memory_);
        }
      }
    } else if (!node->deleted) {
      const std::uint32_t length = content_length(node->content);
      // A position inside a struct gets its own item, as getItemCleanStart does.
      const std::uint32_t step = std::min(count, length);
      if (step < length) {
        doc_->split_at(ID{id.client, static_cast<std::uint32_t>(id.clock + step)});
      }
      pos.index += step;
      count -= step;
    }
    pos.left = id;
    node = doc_->store_.item_at(id);
    pos.right = node == nullptr ? std::nullopt : node->right;
  }
}

TextRef::Pos TextRef::position(Doc::Container& container, std::uint32_t index,
                               bool use_marker) const {
  Pos pos{std::nullopt, container.start, 0, map_with(doc_->memory_)};
  if (use_marker) {
    const auto marker = doc_->find_marker(container, index);
    // A marker a remote change left behind can sit past the wanted index; walk from the head then.
    if (marker.has_value() && marker->item.has_value() && marker->index <= index) {
      if (const Item* node = doc_->store_.item_at(*marker->item)) {
        pos.left = node->left;
        pos.right = marker->item;
        pos.index = marker->index;
        // A text that never held a format has no attribute to recover, and the walk below would
        // cost a full scan to the head on every keystroke.
        if (container.has_formatting) {
          attributes_before(pos);
        }
        advance(pos, index - marker->index);
        return pos;
      }
    }
  }
  advance(pos, index);
  return pos;
}

// A marker starts the walk mid-list, so the formats to its left still apply to what is written there.
// The nearest format for a key wins, including a null one that turns the attribute off.
// simplify: one left walk per marker seek; a text with thousands of format items wants the marker to
// carry the attributes in force instead.
void TextRef::attributes_before(Pos& pos) const {
  if (!pos.right.has_value()) {
    return;
  }
  std::pmr::vector<std::string_view> decided(doc_->memory_);
  const Item* node = doc_->store_.item_at(*pos.right);
  std::optional<ID> cursor = node == nullptr ? std::nullopt : node->left;
  while (cursor.has_value()) {
    const Item* left = doc_->store_.item_at(*cursor);
    if (left == nullptr) {
      break;
    }
    const ContentFormat* format = left->deleted ? nullptr : as_format(left->content);
    if (format != nullptr) {
      bool seen = false;
      for (const std::string_view key : decided) {
        if (key == format->key) {
          seen = true;
          break;
        }
      }
      if (!seen) {
        decided.push_back(format->key);
        if (format->value.kind() != AnyKind::null) {
          attr_set(pos.attributes, format->key, format->value, doc_->memory_);
        }
      }
    }
    cursor = left->left;
  }
}

void TextRef::style(Doc::Container& container, Pos& pos, const AnyMap& attributes,
                    AnyMap& negated) const {
  for (const auto& entry : attributes.entries) {
    // insertAttributes: a run that already says this needs no format item.
    if (same_attr(pos.attributes, entry.first, entry.second)) {
      continue;
    }
    const Any current = attr_get(pos.attributes, entry.first) != nullptr
                            ? *attr_get(pos.attributes, entry.first)
                            : Any{nullptr};
    attr_set(negated, entry.first, current, doc_->memory_);
    ContentFormat format{std::pmr::string(entry.first, doc_->memory_), entry.second};
    const std::optional<ID> id = emit(container, pos.left, pos.right,
                                      Content{Boxed<ContentFormat>(std::move(format), doc_->memory_)});
    pos.right = id;
    forward(pos);
  }
}

void TextRef::restore(Doc::Container& container, Pos& pos, AnyMap& negated) const {
  while (pos.right.has_value()) {
    const Item* node = doc_->store_.item_at(*pos.right);
    if (node == nullptr) {
      break;
    }
    if (node->deleted) {
      forward(pos);
      continue;
    }
    const ContentFormat* format = as_format(node->content);
    if (format == nullptr || !same_attr(negated, format->key, format->value)) {
      break;
    }
    attr_erase(negated, format->key);
    forward(pos);
  }
  for (std::size_t position = 0; position < negated.entries.size(); ++position) {
    const std::pmr::string key(negated.entries[position].first, doc_->memory_);
    const Any value = negated.entries[position].second;
    ContentFormat format{key, value};
    const std::optional<ID> id = emit(container, pos.left, pos.right,
                                      Content{Boxed<ContentFormat>(std::move(format), doc_->memory_)});
    pos.right = id;
    forward(pos);
  }
}

void TextRef::write(Doc::Container& container, Pos& pos, Content content,
                    const AnyMap* attributes) const {
  AnyMap filled = map_with(doc_->memory_);
  if (attributes == nullptr) {
    // YText.insert with no attributes inherits the run's: insertText only nulls what the caller named.
    for (const auto& entry : pos.attributes.entries) {
      attr_set(filled, entry.first, entry.second, doc_->memory_);
    }
  } else {
    for (const auto& entry : attributes->entries) {
      attr_set(filled, entry.first, entry.second, doc_->memory_);
    }
    for (const auto& entry : pos.attributes.entries) {
      if (attr_get(filled, entry.first) == nullptr) {
        attr_set(filled, entry.first, Any{nullptr}, doc_->memory_);
      }
    }
  }
  // minimizeAttributeChanges: step over items that already say what we are about to say.
  while (pos.right.has_value()) {
    const Item* node = doc_->store_.item_at(*pos.right);
    if (node == nullptr) {
      break;
    }
    if (node->deleted) {
      forward(pos);
      continue;
    }
    if (is_format(node->content)) {
      const ContentFormat* format = as_format(node->content);
      if (format != nullptr && same_attr(filled, format->key, format->value)) {
        forward(pos);
        continue;
      }
    }
    break;
  }
  AnyMap negated = map_with(doc_->memory_);
  style(container, pos, filled, negated);
  const std::uint32_t length = content_length(content);
  doc_->update_marker_changes(container, pos.index, length);
  const std::optional<ID> id = emit(container, pos.left, pos.right, std::move(content));
  pos.right = id;
  forward(pos);
  restore(container, pos, negated);
}

void TextRef::rewrite(Doc::Container& container, Pos& pos, std::uint32_t length,
                      const AnyMap& attributes) const {
  while (pos.right.has_value()) {
    const Item* node = doc_->store_.item_at(*pos.right);
    if (node == nullptr) {
      break;
    }
    if (node->deleted) {
      forward(pos);
      continue;
    }
    if (is_format(node->content)) {
      const ContentFormat* format = as_format(node->content);
      if (format != nullptr && same_attr(attributes, format->key, format->value)) {
        forward(pos);
        continue;
      }
    }
    break;
  }
  AnyMap negated = map_with(doc_->memory_);
  style(container, pos, attributes, negated);
  std::uint32_t remaining = length;
  while (pos.right.has_value()) {
    const Item* node = doc_->store_.item_at(*pos.right);
    if (node == nullptr) {
      break;
    }
    if (remaining == 0) {
      if (negated.entries.empty() || (!node->deleted && !is_format(node->content))) {
        break;
      }
    }
    const ID id = *pos.right;
    if (!node->deleted) {
      if (is_format(node->content)) {
        const ContentFormat* format = as_format(node->content);
        const Any* wanted = format == nullptr ? nullptr : attr_get(attributes, format->key);
        if (format != nullptr && wanted != nullptr) {
          if (*wanted == format->value) {
            attr_erase(negated, format->key);
          } else {
            if (remaining == 0) {
              break;
            }
            attr_set(negated, format->key, format->value, doc_->memory_);
          }
          doc_->delete_range(id, content_length(node->content));
        } else if (format != nullptr) {
          attr_set(pos.attributes, format->key, format->value, doc_->memory_);
        }
      } else {
        const std::uint32_t item_length = content_length(node->content);
        // The split makes the left half exactly the part this operation covers.
        if (remaining < item_length) {
          doc_->split_at(ID{id.client, static_cast<std::uint32_t>(id.clock + remaining)});
        }
        remaining -= std::min(remaining, item_length);
      }
    }
    forward(pos);
  }
  if (remaining > 0) {
    // YText.formatText pads a format that reaches past the end with newlines, as Quill expects one.
    // simplify: a retain of 0x7fffffff therefore asks for 2 GiB at once; an allocation failure aborts
    // the process by design, so no cap here.
    std::pmr::string padding(remaining, '\n', doc_->memory_);
    const std::optional<ID> id = emit(container, pos.left, pos.right,
                                      Content{ContentString{std::move(padding), remaining}});
    doc_->update_marker_changes(container, pos.index, remaining);
    pos.right = id;
    forward(pos);
  }
  restore(container, pos, negated);
}

std::size_t TextRef::tidy(std::optional<ID> start,
                          std::optional<ID> current, const AnyMap& start_attributes,
                          AnyMap& current_attributes) const {
  std::optional<ID> end = start;
  std::pmr::vector<std::pair<std::pmr::string, const ContentFormat*>> end_formats(
      doc_->memory_);
  while (end.has_value()) {
    const Item* node = doc_->store_.item_at(*end);
    if (node == nullptr || countable(*node)) {
      break;
    }
    if (!node->deleted && is_format(node->content)) {
      const ContentFormat* format = as_format(node->content);
      if (format != nullptr) {
        const auto found = std::find_if(end_formats.begin(), end_formats.end(),
                                        [format](const auto& entry) {
                                          return entry.first == format->key;
                                        });
        if (found != end_formats.end()) {
          found->second = format;
        } else {
          end_formats.emplace_back(std::pmr::string(format->key, doc_->memory_), format);
        }
      }
    }
    end = node->right;
  }
  std::size_t cleanups = 0;
  bool reached_current = false;
  std::optional<ID> cursor = start;
  while (cursor != end && cursor.has_value()) {
    if (current == cursor) {
      reached_current = true;
    }
    const ID id = *cursor;
    const Item* node = doc_->store_.item_at(id);
    if (node == nullptr) {
      break;
    }
    const ContentFormat* format = node->deleted ? nullptr : as_format(node->content);
    if (format != nullptr) {
      const Any* end_value = nullptr;
      for (const auto& entry : end_formats) {
        if (entry.first == format->key) {
          end_value = entry.second == format ? &entry.second->value : nullptr;
        }
      }
      const bool end_says_something_else = end_value == nullptr;
      if (end_says_something_else || same_attr(start_attributes, format->key, format->value)) {
        doc_->delete_range(id, content_length(node->content));
        ++cleanups;
        if (!reached_current && same_attr(current_attributes, format->key, format->value) &&
            !same_attr(start_attributes, format->key, format->value)) {
          const Any* start_value = attr_get(start_attributes, format->key);
          if (start_value == nullptr || start_value->kind() == AnyKind::null) {
            attr_erase(current_attributes, format->key);
          } else {
            attr_set(current_attributes, format->key, *start_value, doc_->memory_);
          }
        }
      }
      if (!reached_current && !node->deleted && format->value.kind() == AnyKind::null) {
        attr_erase(current_attributes, format->key);
      } else if (!reached_current && !node->deleted) {
        attr_set(current_attributes, format->key, format->value, doc_->memory_);
      }
    }
    const Item* next = doc_->store_.item_at(id);
    cursor = next == nullptr ? std::nullopt : next->right;
  }
  return cleanups;
}

void TextRef::remove(Doc::Container& container, Pos& pos, std::uint32_t length) const {
  const std::uint32_t start_length = length;
  AnyMap start_attributes = map_with(doc_->memory_);
  for (const auto& entry : pos.attributes.entries) {
    attr_set(start_attributes, entry.first, entry.second, doc_->memory_);
  }
  const std::optional<ID> start = pos.right;
  std::uint32_t remaining = length;
  while (remaining > 0 && pos.right.has_value()) {
    const ID id = *pos.right;
    const Item* node = doc_->store_.item_at(id);
    if (node == nullptr) {
      break;
    }
    if (!node->deleted) {
      const ContentKind kind = content_kind(node->content);
      if (kind == ContentKind::type || kind == ContentKind::embed ||
          kind == ContentKind::string) {
        const std::uint32_t item_length = content_length(node->content);
        const std::uint32_t taken = std::min(remaining, item_length);
        if (taken < item_length) {
          doc_->split_at(ID{id.client, static_cast<std::uint32_t>(id.clock + taken)});
        }
        remaining -= taken;
        doc_->delete_range(id, taken);
      }
    }
    forward(pos);
  }
  if (start.has_value()) {
    tidy(start, pos.right, start_attributes, pos.attributes);
  }
  doc_->update_marker_changes(container, pos.index,
                              -static_cast<std::int64_t>(start_length - remaining));
}

std::size_t TextRef::length() const {
  if (doc_ == nullptr) {
    return 0;
  }
  const Doc::Container* found = parent_.has_value() ? doc_->find_container(parent_, {})
                                                    : doc_->find_root(name_);
  return found == nullptr ? 0 : found->length;
}

std::string TextRef::to_string() const {
  if (doc_ == nullptr) {
    return {};
  }
  const Doc::Container* found = parent_.has_value() ? doc_->find_container(parent_, {})
                                                    : doc_->find_root(name_);
  std::string text;
  if (found == nullptr) {
    return text;
  }
  std::optional<ID> cursor = found->start;
  while (cursor.has_value()) {
    const Item* node = doc_->store_.item_at(*cursor);
    if (node == nullptr) {
      break;
    }
    if (!node->deleted && content_kind(node->content) == ContentKind::string) {
      text.append(std::get<ContentString>(node->content).text);
    }
    cursor = node->right;
  }
  return text;
}

std::expected<void, Error> TextRef::insert(std::size_t index, std::string_view text) {
  return insert_text(index, text, nullptr);
}

std::expected<void, Error> TextRef::insert(std::size_t index, std::string_view text,
                                           const AnyMap& attributes) {
  return insert_text(index, text, &attributes);
}

std::expected<void, Error> TextRef::insert_text(std::size_t index, std::string_view text,
                                                const AnyMap* attributes) {
  if (doc_ == nullptr) {
    return std::unexpected(Error::unsupported);
  }
  if (attributes != nullptr) {
    if (const auto problem = attributes_check(*attributes)) {
      return std::unexpected(*problem);
    }
  }
  if (!utf8::is_valid(text)) {
    return std::unexpected(Error::malformed);
  }
  if (text.empty()) {
    return {};
  }
  ContentString value{std::pmr::string(text, doc_->memory_), utf8::utf16_length(text).value_or(0)};
  return insert_content(index, Content{std::move(value)}, attributes);
}

std::expected<void, Error> TextRef::insert_embed(std::size_t index, const Any& embed) {
  const AnyMap attributes{};
  return insert_embed(index, embed, attributes);
}

std::expected<void, Error> TextRef::insert_embed(std::size_t index, const Any& embed,
                                                const AnyMap& attributes) {
  if (doc_ == nullptr) {
    return std::unexpected(Error::unsupported);
  }
  if (const auto problem = any_writable(embed, max_any_depth)) {
    return std::unexpected(*problem);
  }
  if (const auto problem = attributes_check(attributes)) {
    return std::unexpected(*problem);
  }
  return insert_content(index, Content{ContentEmbed{embed}}, &attributes);
}

std::expected<void, Error> TextRef::insert_content(std::size_t index, Content content,
                                                   const AnyMap* attributes) {
  doc_->begin_local();
  Doc::Container& container = box();
  Pos pos = position(container, clamp_position(index), attributes == nullptr);
  write(container, pos, std::move(content), attributes);
  doc_->finish_local();
  return {};
}

void TextRef::erase(std::size_t index, std::size_t length) {
  if (doc_ == nullptr || length == 0) {
    return;
  }
  doc_->begin_local();
  Doc::Container& container = box();
  Pos pos = position(container, clamp_position(index), true);
  remove(container, pos, clamp_position(length));
  doc_->finish_local();
}

std::expected<void, Error> TextRef::format(std::size_t index, std::size_t length,
                                          const AnyMap& attributes) {
  if (doc_ == nullptr) {
    return std::unexpected(Error::unsupported);
  }
  if (const auto problem = attributes_check(attributes)) {
    return std::unexpected(*problem);
  }
  if (length == 0) {
    return {};
  }
  doc_->begin_local();
  Doc::Container& container = box();
  Pos pos = position(container, clamp_position(index), false);
  if (pos.right.has_value()) {
    rewrite(container, pos, clamp_position(length), attributes);
  }
  doc_->finish_local();
  return {};
}

std::expected<void, Error> TextRef::apply_delta(std::span<const Any> delta, bool sanitize) {
  if (doc_ == nullptr) {
    return std::unexpected(Error::unsupported);
  }
  if (const auto problem = any_writable(Any{AnyArray{std::pmr::vector<Any>(delta.begin(), delta.end())}},
                                        max_any_depth)) {
    return std::unexpected(*problem);
  }
  // The whole delta is checked before anything is written: half a Quill delta would leave the text
  // in a state the caller never asked for.
  const auto count_ok = [](const Any* value) {
    return value == nullptr ||
           (value->kind() == AnyKind::integer && value->as_integer() >= 0 &&
            value->as_integer() <= std::int64_t{0x7fffffff});
  };
  for (const Any& operation : delta) {
    if (operation.kind() != AnyKind::map) {
      continue;
    }
    const AnyMap& fields = operation.as_map();
    if (!count_ok(attr_get(fields, "retain")) || !count_ok(attr_get(fields, "delete"))) {
      return std::unexpected(Error::malformed);
    }
  }
  doc_->begin_local();
  Doc::Container& container = box();
  Pos pos{std::nullopt, container.start, 0, map_with(doc_->memory_)};
  const std::size_t last = delta.size();
  for (std::size_t index = 0; index < last; ++index) {
    if (delta[index].kind() != AnyKind::map) {
      continue;
    }
    const AnyMap& operation = delta[index].as_map();
    AnyMap attributes = map_with(doc_->memory_);
    if (const Any* given = attr_get(operation, "attributes"); given != nullptr &&
                                                              given->kind() == AnyKind::map) {
      for (const auto& attribute : given->as_map().entries) {
        attr_set(attributes, attribute.first, attribute.second, doc_->memory_);
      }
    }
    const Any* insert = attr_get(operation, "insert");
    const Any* retain = attr_get(operation, "retain");
    const Any* remove_count = attr_get(operation, "delete");
    if (insert != nullptr) {
      if (insert->kind() == AnyKind::string) {
        std::string_view text = insert->as_string();
        if (!sanitize && index + 1 == last && !pos.right.has_value() && !text.empty() &&
            text.back() == '\n') {
          // Quill assumes the content ends with an empty paragraph; hide one newline of it.
          text.remove_suffix(1);
        }
        {
          if (!text.empty()) {
            ContentString value{std::pmr::string(text, doc_->memory_), utf8::utf16_length(text).value_or(0)};
            write(container, pos, Content{std::move(value)}, &attributes);
          }
        }
      } else {
        write(container, pos, Content{ContentEmbed{*insert}}, &attributes);
      }
    } else if (retain != nullptr) {
      // A negative or oversized count would wrap into a huge unsigned position.
      if (retain->kind() != AnyKind::integer || retain->as_integer() < 0 ||
          retain->as_integer() > std::int64_t{0x7fffffff}) {
        doc_->finish_local();
        return std::unexpected(Error::malformed);
      }
      rewrite(container, pos, static_cast<std::uint32_t>(retain->as_integer()), attributes);
    } else if (remove_count != nullptr) {
      if (remove_count->kind() != AnyKind::integer || remove_count->as_integer() < 0 ||
          remove_count->as_integer() > std::int64_t{0x7fffffff}) {
        doc_->finish_local();
        return std::unexpected(Error::malformed);
      }
      remove(container, pos, static_cast<std::uint32_t>(remove_count->as_integer()));
    }
  }
  doc_->finish_local();
  return {};
}

std::size_t TextRef::cleanup_formatting() {
  if (doc_ == nullptr) {
    return 0;
  }
  doc_->begin_local();
  const std::size_t cleanups = formatting_pass();
  doc_->finish_local();
  return cleanups;
}

std::size_t TextRef::formatting_pass() {
  Doc::Container& container = box();
  std::size_t cleanups = 0;
  std::optional<ID> start = container.start;
  std::optional<ID> end = container.start;
  AnyMap start_attributes = map_with(doc_->memory_);
  AnyMap current_attributes = map_with(doc_->memory_);
  while (end.has_value()) {
    const Item* node = doc_->store_.item_at(*end);
    if (node == nullptr) {
      break;
    }
    if (!node->deleted) {
      const ContentFormat* format = as_format(node->content);
      if (format != nullptr) {
        if (format->value.kind() == AnyKind::null) {
          attr_erase(current_attributes, format->key);
        } else {
          attr_set(current_attributes, format->key, format->value, doc_->memory_);
        }
      } else {
        cleanups += tidy(start, end, start_attributes, current_attributes);
        start_attributes = map_with(doc_->memory_);
        for (const auto& entry : current_attributes.entries) {
          attr_set(start_attributes, entry.first, entry.second, doc_->memory_);
        }
        start = end;
      }
    }
    const Item* next = doc_->store_.item_at(*end);
    end = next == nullptr ? std::nullopt : next->right;
  }
  return cleanups;
}

// cleanupContextlessFormattingGap: a format item next to deleted ones may repeat a key its neighbour
// already sets, and the second one is redundant. The attributes of the position do not matter here,
// which is why this pass is cheap.
std::size_t TextRef::contextless_pass(std::optional<ID> item) {
  std::optional<ID> cursor = item;
  while (cursor.has_value()) {
    const Item* node = doc_->store_.item_at(*cursor);
    if (node == nullptr || !node->right.has_value()) {
      break;
    }
    const Item* right = doc_->store_.item_at(*node->right);
    if (right != nullptr && !right->deleted && content_countable(right->content)) {
      break;
    }
    cursor = node->right;
  }
  std::pmr::vector<std::string_view> seen(doc_->memory_);
  std::size_t cleanups = 0;
  while (cursor.has_value()) {
    const Item* node = doc_->store_.item_at(*cursor);
    if (node == nullptr) {
      break;
    }
    // Yjs stops at the first visible content item: the gap it started from is all it looks at.
    if (!node->deleted && content_countable(node->content)) {
      break;
    }
    if (!node->deleted) {
      const ContentFormat* format = as_format(node->content);
      if (format != nullptr) {
        bool known = false;
        for (const std::string_view key : seen) {
          if (key == format->key) {
            known = true;
            break;
          }
        }
        if (known) {
          doc_->delete_range(node->id, content_length(node->content));
          ++cleanups;
        } else {
          seen.push_back(format->key);
        }
      }
    }
    cursor = node->left;
  }
  return cleanups;
}


namespace {

// The container an item was written into: its parent item, or the root name. Same two helpers as
// src/integrate.cpp, which keeps them to itself.
std::optional<ID> item_parent_id(const Item& item) {
  if (const auto* parent = std::get_if<ParentItem>(&item.parent)) {
    return parent->id;
  }
  return std::nullopt;
}

std::string_view item_root_key(const Item& item) {
  if (const auto* parent = std::get_if<ParentKey>(&item.parent)) {
    return parent->key;
  }
  return {};
}

// One delta operation: {insert: value} / {retain: n} / {delete: n}, plus its attributes when it has
// any. Yjs builds the same objects by hand in YTextEvent.
Any op_with(std::string_view kind, const Any& value, const AnyMap& attributes,
            std::pmr::memory_resource* memory) {
  AnyMap op = map_with(memory);
  op.entries.emplace_back(std::pmr::string(kind, memory), value);
  // A null attribute is a reset the reader must see, so it is kept as null.
  if (!attributes.entries.empty()) {
    AnyMap kept = map_with(memory);
    for (const auto& entry : attributes.entries) {
      kept.entries.emplace_back(std::pmr::string(entry.first, memory), entry.second);
    }
    op.entries.emplace_back(std::pmr::string("attributes", memory), Any{std::move(kept)});
  }
  return Any{std::move(op)};
}


}

std::vector<Any> TextRef::to_delta() const {
  std::vector<Any> ops;
  if (doc_ == nullptr) {
    return ops;
  }
  const Doc::Container* found = parent_.has_value() ? doc_->find_container(parent_, {})
                                                    : doc_->find_root(name_);
  if (found == nullptr) {
    return ops;
  }
  AnyMap current = map_with(doc_->memory_);
  std::string pending;
  auto flush = [&]() {
    if (!pending.empty()) {
      ops.push_back(op_with("insert", Any{std::string_view(pending)}, current, doc_->memory_));
      pending.clear();
    }
  };
  std::optional<ID> cursor = found->start;
  while (cursor.has_value()) {
    const Item* item = doc_->store_.item_at(*cursor);
    if (item == nullptr) {
      break;
    }
    if (!item->deleted) {
      switch (content_kind(item->content)) {
        case ContentKind::string:
          pending.append(std::get<ContentString>(item->content).text);
          break;
        case ContentKind::embed:
          flush();
          ops.push_back(op_with("insert", std::get<ContentEmbed>(item->content).embed, current,
                                doc_->memory_));
          break;
        case ContentKind::type:
          flush();
          ops.push_back(op_with("insert", Any{AnyMap{std::pmr::vector<std::pair<std::pmr::string, Any>>(doc_->memory_)}},
                                current, doc_->memory_));
          break;
        case ContentKind::format: {
          const ContentFormat* format = as_format(item->content);
          if (format != nullptr) {
            flush();
            if (format->value.kind() == AnyKind::null) {
              attr_erase(current, format->key);
            } else {
              attr_set(current, format->key, format->value, doc_->memory_);
            }
          }
          break;
        }
        default:
          break;
      }
    }
    cursor = item->right;
  }
  flush();
  return ops;
}

std::vector<Any> TextRef::delta(Doc& doc, const Doc::Container& box, const StateVector& before,
                                const DeleteSet& deletes) {
  std::pmr::memory_resource* memory = doc.memory_;
  std::vector<Any> ops;
  AnyMap current = map_with(memory);
  AnyMap old = map_with(memory);
  AnyMap attrs = map_with(memory);
  std::string text;
  Any value;
  bool has_value = false;
  std::uint32_t delete_len = 0;
  std::uint32_t retain = 0;
  int action = 0;
  auto add_op = [&]() {
    if (action == 1 && (!text.empty() || has_value)) {
      ops.push_back(op_with("insert", has_value ? value : Any{std::string_view(text)}, current,
                            memory));
    } else if (action == 2 && delete_len > 0) {
      ops.push_back(op_with("delete", Any{static_cast<std::int64_t>(delete_len)},
                            map_with(memory), memory));
    } else if (action == 3 && retain > 0) {
      ops.push_back(op_with("retain", Any{static_cast<std::int64_t>(retain)}, attrs, memory));
    }
    action = 0;
    text.clear();
    value = Any{};
    has_value = false;
    delete_len = 0;
    retain = 0;
  };
  const auto set_current = [&](const ContentFormat& format) {
    if (format.value.kind() == AnyKind::null) {
      attr_erase(current, format.key);
    } else {
      attr_set(current, format.key, format.value, memory);
    }
  };
  std::optional<ID> cursor = box.start;
  while (cursor.has_value()) {
    const Item* item = doc.store_.item_at(*cursor);
    if (item == nullptr) {
      break;
    }
    const bool added = item->id.clock >= before.get(item->id.client);
    const bool removed = deletes.contains(ID{item->id.client, item->id.clock});
    const ContentKind kind = content_kind(item->content);
    if (kind == ContentKind::string) {
      if (added && !removed) {
        if (action != 1) {
          add_op();
          action = 1;
        }
        text.append(std::get<ContentString>(item->content).text);
      } else if (!added && removed) {
        if (action != 2) {
          add_op();
          action = 2;
        }
        delete_len += content_length(item->content);
      } else if (!added && !item->deleted) {
        if (action != 3) {
          add_op();
          action = 3;
        }
        retain += content_length(item->content);
      }
    } else if (kind == ContentKind::embed || kind == ContentKind::type) {
      if (added && !removed) {
        add_op();
        action = 1;
        if (kind == ContentKind::embed) {
          value = std::get<ContentEmbed>(item->content).embed;
        } else {
          value = Any{AnyMap{std::pmr::vector<std::pair<std::pmr::string, Any>>(memory)}};
        }
        has_value = true;
        add_op();
      } else if (!added && removed) {
        if (action != 2) {
          add_op();
          action = 2;
        }
        delete_len += 1;
      } else if (!added && !item->deleted) {
        if (action != 3) {
          add_op();
          action = 3;
        }
        retain += 1;
      }
    } else if (kind == ContentKind::format) {
      const ContentFormat* format = as_format(item->content);
      if (format != nullptr) {
        if (added && !removed) {
          const Any now = attr_get(current, format->key) != nullptr
                              ? *attr_get(current, format->key)
                              : Any{nullptr};
          if (!(now == format->value)) {
            if (action == 3) {
              add_op();
            }
            if (same_attr(old, format->key, format->value)) {
              attr_erase(attrs, format->key);
            } else {
              attr_set(attrs, format->key, format->value, memory);
            }
          }
        } else if (!added && removed) {
          attr_set(old, format->key, format->value, memory);
          const Any now = attr_get(current, format->key) != nullptr
                              ? *attr_get(current, format->key)
                              : Any{nullptr};
          if (!(now == format->value)) {
            if (action == 3) {
              add_op();
            }
            attr_set(attrs, format->key, now, memory);
          }
        } else if (!added && !item->deleted) {
          attr_set(old, format->key, format->value, memory);
          if (attr_get(attrs, format->key) != nullptr) {
            if (!same_attr(attrs, format->key, format->value)) {
              if (action == 3) {
                add_op();
              }
              if (format->value.kind() == AnyKind::null) {
                attr_erase(attrs, format->key);
              } else {
                attr_set(attrs, format->key, format->value, memory);
              }
            }
          }
        }
        if (!item->deleted) {
          // An insert run ends where the attributes change, so the op carries the ones it was
          // written with.
          if (action == 1) {
            add_op();
          }
          set_current(*format);
        }
      }
    }
    cursor = item->right;
  }
  add_op();
  while (!ops.empty() && ops.back().kind() == AnyKind::map &&
         attr_get(ops.back().as_map(), "retain") != nullptr &&
         attr_get(ops.back().as_map(), "attributes") == nullptr) {
    ops.pop_back();
  }
  return ops;
}

Connection TextRef::observe(TextObserver observer, void* context) {
  if (doc_ == nullptr) {
    return Connection{};
  }
  return Connection{doc_->lifetime_, doc_->add_text_observer(parent_, name_, observer, context)};
}

bool TextRef::same_as(const TextRef& other) const {
  return doc_ == other.doc_ && parent_ == other.parent_ && name_ == other.name_;
}

// cleanupYTextAfterTransaction: a remote change can leave a format item that says what the list
// already says. Yjs deletes those in a transaction of its own, so their delete ranges travel as their
// own update; that is why this opens one instead of folding the work into the caller's transaction.
void Doc::cleanup_text_after_transaction(const TransactionState& state) {
  std::pmr::vector<Container*> full_cleanup(memory_);
  const auto remembered = [&](const Container* box) {
    return std::find(full_cleanup.begin(), full_cleanup.end(), box) != full_cleanup.end();
  };
  const auto remember = [&](Container* box) {
    if (!remembered(box)) {
      full_cleanup.push_back(box);
    }
  };
  const auto container_of = [this](const Item& item) {
    return find_container(item_parent_id(item), item_root_key(item));
  };
  const auto touched = [](Container* box) {
    return box != nullptr && box->has_formatting;
  };

  // A format item this transaction added means the attributes around it changed, and only a full pass
  // can tell which of them are now redundant.
  // simplify: walks the store by client, where Yjs walks the containers it touched in insertion order,
  // so a transaction that formats two texts may run the two full passes in the other order.
  for (const StructStore::ClientStructs& block : store_.clients) {
    const std::uint32_t from = state.before.get(block.client);
    const std::uint32_t after = store_.state_of(block.client);
    if (from == after || block.structs.empty()) {
      continue;
    }
    std::size_t index = struct_index_at(block, from);
    while (index < block.structs.size() && struct_clock(block.structs[index]) < after) {
      const Item* item = std::get_if<Item>(&block.structs[index]);
      if (item != nullptr && !item->deleted &&
          content_kind(item->content) == ContentKind::format) {
        Container* box = container_of(*item);
        if (touched(box)) {
          remember(box);
        }
      }
      ++index;
    }
  }

  StatePointer inner = take_state();
  for (const StructStore::ClientStructs& block : store_.clients) {
    (void)inner->before.set(block.client, store_.state_of(block.client));
  }
  transactions_.push_back(std::move(inner));
  for (const ID& deleted : state.deleted) {
    const std::optional<ItemRef> ref = store_.locate(deleted);
    if (!ref.has_value()) {
      continue;
    }
    const Struct& value = store_.at(*ref);
    const Item* item = std::get_if<Item>(&value);
    if (item == nullptr) {
      continue;
    }
    Container* box = container_of(*item);
    if (!touched(box)) {
      continue;
    }
    if (remembered(box)) {
      continue;
    }
    if (content_kind(item->content) == ContentKind::format) {
      remember(box);
    } else {
      TextRef ref_text{this, box->parent, box->name};
      ref_text.contextless_pass(item->id);
    }
  }
  for (Container* box : full_cleanup) {
    TextRef ref_text{this, box->parent, box->name};
    ref_text.formatting_pass();
  }
  StatePointer done = std::move(transactions_.back());
  transactions_.pop_back();
  run_cleanup(*done);
  recycle(std::move(done));
}

TextRef Doc::text(std::string_view root_name) {
  if (!utf8::is_valid(root_name)) {
    return TextRef{};
  }
  return TextRef{this, std::nullopt, root_name};
}

}
