// yjs/src/types/YText.js: the rich-text type, on the list core of src/sequence.cpp.
#include "ycpp/text.hpp"

#include "ycpp/array.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/map.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <string_view>
#include <utility>

#include "ycpp/content.hpp"
#include "ycpp/item.hpp"
#include "ycpp/snapshot.hpp"
#include "ycpp/store.hpp"
#include "ycpp/utf8.hpp"

#include "text_shared.hpp"

namespace ycpp {

using namespace text_detail;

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

// Wire-facing fields keep ids: a slot is a position in this document, an origin is a coordinate in
// everyone's. The right origin of a new item is its right neighbour's id.
std::optional<ID> id_of(const StructStore& store, Slot slot) {
  const Item* item = slot == no_slot ? nullptr : store.item_at_slot(slot);
  return item == nullptr ? std::nullopt : std::optional<ID>{item->id};
}

}

std::optional<ID> TextRef::tail_of(std::optional<ID> left) const {
  if (!left.has_value()) {
    return std::nullopt;
  }
  const Item* node = doc()->store_.item_at(*left);
  return node == nullptr ? std::nullopt : std::optional<ID>(tail_id(*left, content_length(node->content)));
}

Slot TextRef::emit(Doc::Container& container, Slot left, std::optional<ID> right,
                   Content content) const {
  Item item{};
  item.id = ID{doc()->client_id_, doc()->store_.state_of(doc()->client_id_)};
  if (left != no_slot) {
    if (const Item* node = doc()->store_.item_at_slot(left)) {
      item.origin = tail_id(node->id, content_length(node->content));
    }
  }
  item.right_origin = right;
  item.parent = container.parent.has_value() ? Parent{ParentItem{*container.parent}}
                                             : Parent{ParentKey{container.name}};
  item.content = std::move(content);
  return doc()->integrate(std::move(item));
}

void TextRef::forward(Pos& pos) const {
  if (pos.right == no_slot) {
    return;
  }
  const Slot id = pos.right;
  const Item* node = doc()->store_.item_at_slot(id);
  if (node == nullptr) {
    pos.right = no_slot;
    return;
  }
  if (is_format(node->content)) {
    if (!node->deleted) {
      const ContentFormat* format = as_format(node->content);
      if (format != nullptr) {
        if (format->value.kind() == AnyKind::null) {
          attr_erase(pos.attributes, format->key);
        } else {
          attr_set(pos.attributes, format->key, format->value, doc()->memory_);
        }
      }
    }
  } else if (!node->deleted) {
    pos.index += content_length(node->content);
  }
  pos.left = id;
  pos.right = node->right;
}

void TextRef::advance(Pos& pos, std::uint32_t count) const {
  while (pos.right != no_slot && count > 0) {
    const Slot id = pos.right;
    const Item* node = doc()->store_.item_at_slot(id);
    if (node == nullptr) {
      pos.right = no_slot;
      return;
    }
    if (is_format(node->content)) {
      if (!node->deleted && as_format(node->content) != nullptr) {
        const ContentFormat* format = as_format(node->content);
        if (format->value.kind() == AnyKind::null) {
          attr_erase(pos.attributes, format->key);
        } else {
          attr_set(pos.attributes, format->key, format->value, doc()->memory_);
        }
      }
    } else if (!node->deleted) {
      const std::uint32_t length = content_length(node->content);
      const ID item_id = node->id;
      // A position inside a struct gets its own item, as getItemCleanStart does.
      const std::uint32_t step = std::min(count, length);
      if (step < length) {
        doc()->split_at(ID{item_id.client, static_cast<std::uint32_t>(item_id.clock + step)});
      }
      pos.index += step;
      count -= step;
    }
    pos.left = id;
    const Item* landed = doc()->store_.item_at_slot(id);
    pos.right = landed == nullptr ? no_slot : landed->right;
  }
}

TextRef::Pos TextRef::position(Doc::Container& container, std::uint32_t index,
                               bool use_marker) const {
  Pos pos{no_slot, container.start, 0, map_with(doc()->memory_)};
  if (use_marker) {
    const auto marker = doc()->find_marker(container, index);
    // A marker a remote change left behind can sit past the wanted index; walk from the head then.
    if (marker.has_value() && marker->item != no_slot && marker->index <= index) {
      if (const Item* node = doc()->store_.item_at_slot(marker->item)) {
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
  if (pos.right == no_slot) {
    return;
  }
  std::pmr::vector<std::string_view> decided(doc()->memory_);
  const Item* node = doc()->store_.item_at_slot(pos.right);
  Slot cursor = node == nullptr ? no_slot : node->left;
  for (std::size_t steps = doc()->store_.slot_count(); cursor != no_slot && steps != 0; --steps) {
    const Item* left = doc()->store_.item_at_slot(cursor);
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
          attr_set(pos.attributes, format->key, format->value, doc()->memory_);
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
    attr_set(negated, entry.first, current, doc()->memory_);
    ContentFormat format{std::pmr::string(entry.first, doc()->memory_), entry.second};
    const Slot id = emit(container, pos.left, id_of(doc()->store_, pos.right),
                         Content{Boxed<ContentFormat>(std::move(format), doc()->memory_)});
    pos.right = id;
    forward(pos);
  }
}

void TextRef::restore(Doc::Container& container, Pos& pos, AnyMap& negated) const {
  while (pos.right != no_slot) {
    const Item* node = doc()->store_.item_at_slot(pos.right);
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
    const std::pmr::string key(negated.entries[position].first, doc()->memory_);
    const Any value = negated.entries[position].second;
    ContentFormat format{key, value};
    const Slot id = emit(container, pos.left, id_of(doc()->store_, pos.right),
                         Content{Boxed<ContentFormat>(std::move(format), doc()->memory_)});
    pos.right = id;
    forward(pos);
  }
}

void TextRef::write(Doc::Container& container, Pos& pos, Content content,
                    const AnyMap* attributes) const {
  AnyMap filled = map_with(doc()->memory_);
  if (attributes == nullptr) {
    // YText.insert with no attributes inherits the run's: insertText only nulls what the caller named.
    for (const auto& entry : pos.attributes.entries) {
      attr_set(filled, entry.first, entry.second, doc()->memory_);
    }
  } else {
    for (const auto& entry : attributes->entries) {
      attr_set(filled, entry.first, entry.second, doc()->memory_);
    }
    for (const auto& entry : pos.attributes.entries) {
      if (attr_get(filled, entry.first) == nullptr) {
        attr_set(filled, entry.first, Any{nullptr}, doc()->memory_);
      }
    }
  }
  // minimizeAttributeChanges: step over items that already say what we are about to say.
  while (pos.right != no_slot) {
    const Item* node = doc()->store_.item_at_slot(pos.right);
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
  AnyMap negated = map_with(doc()->memory_);
  style(container, pos, filled, negated);
  const std::uint32_t length = content_length(content);
  doc()->update_marker_changes(container, pos.index, length);
  const Slot id = emit(container, pos.left, id_of(doc()->store_, pos.right), std::move(content));
  pos.right = id;
  forward(pos);
  restore(container, pos, negated);
}

void TextRef::rewrite(Doc::Container& container, Pos& pos, std::uint32_t length,
                      const AnyMap& attributes) const {
  while (pos.right != no_slot) {
    const Item* node = doc()->store_.item_at_slot(pos.right);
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
  AnyMap negated = map_with(doc()->memory_);
  style(container, pos, attributes, negated);
  std::uint32_t remaining = length;
  while (pos.right != no_slot) {
    const Item* node = doc()->store_.item_at_slot(pos.right);
    if (node == nullptr) {
      break;
    }
    if (remaining == 0) {
      if (negated.entries.empty() || (!node->deleted && !is_format(node->content))) {
        break;
      }
    }
    const ID id = node->id;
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
            attr_set(negated, format->key, format->value, doc()->memory_);
          }
          doc()->delete_range(id, content_length(node->content));
        } else if (format != nullptr) {
          attr_set(pos.attributes, format->key, format->value, doc()->memory_);
        }
      } else {
        const std::uint32_t item_length = content_length(node->content);
        // The split makes the left half exactly the part this operation covers.
        if (remaining < item_length) {
          doc()->split_at(ID{id.client, static_cast<std::uint32_t>(id.clock + remaining)});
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
    std::pmr::string padding(remaining, '\n', doc()->memory_);
    const Slot id = emit(container, pos.left, id_of(doc()->store_, pos.right),
                         Content{ContentString{std::move(padding), remaining}});
    doc()->update_marker_changes(container, pos.index, remaining);
    pos.right = id;
    forward(pos);
  }
  restore(container, pos, negated);
}

void TextRef::remove(Doc::Container& container, Pos& pos, std::uint32_t length) const {
  const std::uint32_t start_length = length;
  AnyMap start_attributes = map_with(doc()->memory_);
  for (const auto& entry : pos.attributes.entries) {
    attr_set(start_attributes, entry.first, entry.second, doc()->memory_);
  }
  const Slot start = pos.right;
  std::uint32_t remaining = length;
  while (remaining > 0 && pos.right != no_slot) {
    const Item* node = doc()->store_.item_at_slot(pos.right);
    if (node == nullptr) {
      break;
    }
    const ID id = node->id;
    if (!node->deleted) {
      const ContentKind kind = content_kind(node->content);
      if (kind == ContentKind::type || kind == ContentKind::embed ||
          kind == ContentKind::string) {
        const std::uint32_t item_length = content_length(node->content);
        const std::uint32_t taken = std::min(remaining, item_length);
        if (taken < item_length) {
          doc()->split_at(ID{id.client, static_cast<std::uint32_t>(id.clock + taken)});
        }
        remaining -= taken;
        doc()->delete_range(id, taken);
      }
    }
    forward(pos);
  }
  if (start != no_slot) {
    tidy(start, pos.right, start_attributes, pos.attributes);
  }
  doc()->update_marker_changes(container, pos.index,
                              -static_cast<std::int64_t>(start_length - remaining));
}

std::size_t TextRef::length() const {
  if (doc() == nullptr) {
    return 0;
  }
  const Doc::Container* found = parent_.has_value() ? doc()->find_container(parent_, {})
                                                    : doc()->find_root(name_);
  return found == nullptr ? 0 : found->length;
}

std::string TextRef::to_string() const {
  if (doc() == nullptr) {
    return {};
  }
  const Doc::Container* found = parent_.has_value() ? doc()->find_container(parent_, {})
                                                    : doc()->find_root(name_);
  std::string text;
  if (found == nullptr) {
    return text;
  }
  Slot cursor = found->start;
  for (std::size_t steps = doc()->store_.slot_count(); cursor != no_slot && steps != 0; --steps) {
    const Item* node = doc()->store_.item_at_slot(cursor);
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
  if (doc() == nullptr) {
    return std::unexpected(Error::unsupported);
  }
  if (attributes != nullptr) {
    if (const auto problem = attributes_check(*attributes)) {
      return std::unexpected(*problem);
    }
  }
  // One pass for the paste: utf16_length rejects ill-formed bytes while it counts the units.
  const std::optional<std::uint32_t> units = utf8::utf16_length(text);
  if (!units.has_value()) {
    return std::unexpected(Error::malformed);
  }
  if (text.empty()) {
    return {};
  }
  ContentString value{std::pmr::string(text, doc()->memory_), *units};
  return insert_content(index, Content{std::move(value)}, attributes);
}

std::expected<void, Error> TextRef::insert_embed(std::size_t index, const Any& embed) {
  const AnyMap attributes{};
  return insert_embed(index, embed, attributes);
}

std::expected<void, Error> TextRef::insert_embed(std::size_t index, const Any& embed,
                                                const AnyMap& attributes) {
  if (doc() == nullptr) {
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
  doc()->begin_local();
  Doc::Container& container = box();
  Pos pos = position(container, clamp_position(index), attributes == nullptr);
  const std::size_t inherited = pos.attributes.entries.size();
  const std::size_t named = attributes == nullptr ? 0 : attributes->entries.size();
  // write emits the content once plus at most one format item per attribute involved on each side.
  if (!doc()->clock_room(content_length(content) + 2 * (inherited + named))) {
    doc()->cancel_local();
    return std::unexpected(Error::clock_exhausted);
  }
  write(container, pos, std::move(content), attributes);
  doc()->finish_local();
  return {};
}

std::optional<ID> TextRef::insert_type(std::size_t index, std::uint32_t type_ref,
                                      std::string_view node_name) {
  if (doc() == nullptr) {
    return std::nullopt;
  }
  // Yjs writes an embedded type through the text so it carries the formatting in force there;
  // ycpp writes it unformatted, the way ArrayRef::insert_type does.
  return doc()->insert_content(
      box(), index, Content{ContentType{type_ref, std::pmr::string(node_name, doc()->memory_)}});
}

void TextRef::erase(std::size_t index, std::size_t length) {
  if (doc() == nullptr || length == 0) {
    return;
  }
  doc()->begin_local();
  Doc::Container& container = box();
  Pos pos = position(container, clamp_position(index), true);
  remove(container, pos, clamp_position(length));
  doc()->finish_local();
}

std::expected<void, Error> TextRef::format(std::size_t index, std::size_t length,
                                          const AnyMap& attributes) {
  if (doc() == nullptr) {
    return std::unexpected(Error::unsupported);
  }
  if (const auto problem = attributes_check(attributes)) {
    return std::unexpected(*problem);
  }
  // Yrs clamps the range to the text: formatting past the end must not append the newline Quill
  // padding would, unlike a retain in apply_delta.
  const std::uint32_t size = box().length;
  length = index >= size ? 0 : std::min<std::size_t>(length, size - index);
  if (length == 0) {
    return {};
  }
  doc()->begin_local();
  Doc::Container& container = box();
  Pos pos = position(container, clamp_position(index), false);
  // rewrite pads a format that reaches past the end with one item, and sets or restores one format
  // item per attribute involved.
  if (!doc()->clock_room(clamp_position(length) + 2 * (attributes.entries.size() +
                                                       pos.attributes.entries.size()))) {
    doc()->cancel_local();
    return std::unexpected(Error::clock_exhausted);
  }
  if (pos.right != no_slot) {
    rewrite(container, pos, clamp_position(length), attributes);
  }
  doc()->finish_local();
  return {};
}

MapRef TextRef::insert_map(std::size_t index) {
  const std::optional<ID> id = insert_type(index, map_ref, {});
  return id.has_value() ? MapRef{lifetime_, *id, {}} : MapRef{};
}

TextRef TextRef::insert_text(std::size_t index) {
  const std::optional<ID> id = insert_type(index, text_ref, {});
  return id.has_value() ? TextRef{lifetime_, *id, {}} : TextRef{};
}

ArrayRef TextRef::insert_array(std::size_t index) {
  const std::optional<ID> id = insert_type(index, array_ref, {});
  return id.has_value() ? ArrayRef{lifetime_, *id, {}} : ArrayRef{};
}

std::optional<std::pair<ID, std::uint32_t>> TextRef::embedded_type(std::size_t index) const {
  if (doc() == nullptr) {
    return std::nullopt;
  }
  const Doc::Container* found = parent_.has_value() ? doc()->find_container(parent_, {})
                                                    : doc()->find_root(name_);
  if (found == nullptr) {
    return std::nullopt;
  }
  // Format items take no room, so an embedded type sits at the same position whatever formatting
  // its run carries.
  // simplify: one walk per lookup, so resolving many positions costs a walk each; a caller that
  // needs every embed at once uses runs(), which carries each item's id.
  std::size_t offset = 0;
  Slot cursor = found->start;
  for (std::size_t steps = doc()->store_.slot_count(); cursor != no_slot && steps != 0; --steps) {
    const Item* item = doc()->store_.item_at_slot(cursor);
    if (item == nullptr) {
      break;
    }
    cursor = item->right;
    if (item->deleted || as_format(item->content) != nullptr) {
      continue;
    }
    if (const ContentType* type = std::get_if<ContentType>(&item->content)) {
      if (offset == index) {
        return std::pair<ID, std::uint32_t>{item->id, type->type_ref};
      }
      ++offset;
      continue;
    }
    offset += content_length(item->content);
    if (offset > index) {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

MapRef TextRef::child_map(std::size_t index) const {
  const auto found = embedded_type(index);
  return found.has_value() && found->second == map_ref ? MapRef{lifetime_, found->first, {}}
                                                       : MapRef{};
}

TextRef TextRef::child_text(std::size_t index) const {
  const auto found = embedded_type(index);
  return found.has_value() && found->second == text_ref ? TextRef{lifetime_, found->first, {}}
                                                        : TextRef{};
}

ArrayRef TextRef::child_array(std::size_t index) const {
  const auto found = embedded_type(index);
  return found.has_value() && found->second == array_ref ? ArrayRef{lifetime_, found->first, {}}
                                                         : ArrayRef{};
}

std::expected<void, Error> TextRef::apply_delta(std::span<const Any> delta, bool sanitize) {
  if (doc() == nullptr) {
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
  doc()->begin_local();
  Doc::Container& container = box();
  Pos pos{no_slot, container.start, 0, map_with(doc()->memory_)};
  const std::size_t last = delta.size();
  for (std::size_t index = 0; index < last; ++index) {
    if (delta[index].kind() != AnyKind::map) {
      continue;
    }
    const AnyMap& operation = delta[index].as_map();
    AnyMap attributes = map_with(doc()->memory_);
    if (const Any* given = attr_get(operation, "attributes"); given != nullptr &&
                                                              given->kind() == AnyKind::map) {
      for (const auto& attribute : given->as_map().entries) {
        attr_set(attributes, attribute.first, attribute.second, doc()->memory_);
      }
    }
    const Any* insert = attr_get(operation, "insert");
    const Any* retain = attr_get(operation, "retain");
    const Any* remove_count = attr_get(operation, "delete");
    if (insert != nullptr) {
      if (insert->kind() == AnyKind::string) {
        std::string_view text = insert->as_string();
        if (!sanitize && index + 1 == last && pos.right == no_slot && !text.empty() &&
            text.back() == '\n') {
          // Quill assumes the content ends with an empty paragraph; hide one newline of it.
          text.remove_suffix(1);
        }
        {
          if (!text.empty()) {
            ContentString value{std::pmr::string(text, doc()->memory_), utf8::utf16_length(text).value_or(0)};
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
        doc()->finish_local();
        return std::unexpected(Error::malformed);
      }
      rewrite(container, pos, static_cast<std::uint32_t>(retain->as_integer()), attributes);
    } else if (remove_count != nullptr) {
      if (remove_count->kind() != AnyKind::integer || remove_count->as_integer() < 0 ||
          remove_count->as_integer() > std::int64_t{0x7fffffff}) {
        doc()->finish_local();
        return std::unexpected(Error::malformed);
      }
      remove(container, pos, static_cast<std::uint32_t>(remove_count->as_integer()));
    }
  }
  doc()->finish_local();
  return {};
}

std::size_t TextRef::cleanup_formatting() {
  if (doc() == nullptr) {
    return 0;
  }
  doc()->begin_local();
  const std::size_t cleanups = formatting_pass();
  doc()->finish_local();
  return cleanups;
}


namespace {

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

// Yjs reads a missing attribute as undefined, so an attribute holding undefined is no ychange either.
const Any* ychange_of(const AnyMap& attributes) {
  const Any* change = attr_get(attributes, "ychange");
  return change != nullptr && change->kind() != AnyKind::undefined ? change : nullptr;
}

// Whether the run already carries the mark Yjs compares against before adding a new one: the same
// kind for the same client.
bool ychange_is(const AnyMap& attributes, std::uint64_t client, std::string_view type) {
  const Any* change = ychange_of(attributes);
  if (change == nullptr || change->kind() != AnyKind::map) {
    return false;
  }
  const Any* user = attr_get(change->as_map(), "user");
  const Any* kind = attr_get(change->as_map(), "type");
  return user != nullptr && user->kind() == AnyKind::integer &&
         static_cast<std::uint64_t>(user->as_integer()) == client && kind != nullptr &&
         kind->kind() == AnyKind::string && kind->as_string() == type;
}

// What to do with the ychange attribute before writing an item, following Yjs's chain: an item
// invisible at the snapshot is removed, one visible at the snapshot but not at the previous snapshot
// is added, and any other item drops a mark left over from the run before it.
enum class YChange { keep, added, removed, clear };

YChange ychange_transition(const AnyMap& attributes, ID id, bool at_snapshot,
                           bool previous_tested, bool at_previous) {
  if (!at_snapshot) {
    return ychange_is(attributes, id.client, "removed") ? YChange::keep : YChange::removed;
  }
  if (previous_tested && !at_previous) {
    return ychange_is(attributes, id.client, "added") ? YChange::keep : YChange::added;
  }
  return ychange_of(attributes) != nullptr ? YChange::clear : YChange::keep;
}

// The default mark Yjs uses when a caller gives no computeYChange.
void mark_ychange(AnyMap& attributes, std::string_view type,
                  std::pmr::memory_resource* memory) {
  AnyMap change = map_with(memory);
  change.entries.emplace_back(std::pmr::string("type", memory), Any{std::string_view(type)});
  attr_set(attributes, "ychange", Any{std::move(change)}, memory);
}

// What a run inserts, as toDelta builds the operation: its text, its embed, or the empty map a
// shared type stands for in a delta.
Any run_value(const TextRun& run, std::pmr::memory_resource* memory) {
  if (run.insert.has_value()) {
    return *run.insert;
  }
  if (run.type.has_value()) {
    return Any{AnyMap{std::pmr::vector<std::pair<std::pmr::string, Any>>(memory)}};
  }
  return Any{std::string_view(run.text)};
}


}

std::vector<Any> TextRef::to_delta() const {
  std::vector<Any> ops;
  if (doc() == nullptr) {
    return ops;
  }
  const Doc::Container* found = parent_.has_value() ? doc()->find_container(parent_, {})
                                                    : doc()->find_root(name_);
  if (found == nullptr) {
    return ops;
  }
  AnyMap current = map_with(doc()->memory_);
  std::string pending;
  auto flush = [&]() {
    if (!pending.empty()) {
      ops.push_back(op_with("insert", Any{std::string_view(pending)}, current, doc()->memory_));
      pending.clear();
    }
  };
  Slot cursor = found->start;
  for (std::size_t steps = doc()->store_.slot_count(); cursor != no_slot && steps != 0; --steps) {
    const Item* item = doc()->store_.item_at_slot(cursor);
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
                                doc()->memory_));
          break;
        case ContentKind::type:
          flush();
          ops.push_back(op_with("insert", Any{AnyMap{std::pmr::vector<std::pair<std::pmr::string, Any>>(doc()->memory_)}},
                                current, doc()->memory_));
          break;
        case ContentKind::format: {
          const ContentFormat* format = as_format(item->content);
          if (format != nullptr) {
            flush();
            if (format->value.kind() == AnyKind::null) {
              attr_erase(current, format->key);
            } else {
              attr_set(current, format->key, format->value, doc()->memory_);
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

std::vector<TextRun> TextRef::runs() const {
  std::vector<TextRun> result;
  if (doc() == nullptr) {
    return result;
  }
  const Doc::Container* found = parent_.has_value() ? doc()->find_container(parent_, {})
                                                    : doc()->find_root(name_);
  if (found == nullptr) {
    return result;
  }
  AnyMap current = map_with(doc()->memory_);
  bool glue = false;
  Slot cursor = found->start;
  for (std::size_t steps = doc()->store_.slot_count(); cursor != no_slot && steps != 0; --steps) {
    const Item* item = doc()->store_.item_at_slot(cursor);
    if (item == nullptr) {
      break;
    }
    if (!item->deleted) {
      switch (content_kind(item->content)) {
        case ContentKind::string: {
          const std::pmr::string& part = std::get<ContentString>(item->content).text;
          if (glue) {
            result.back().text.append(part);
          } else {
            result.push_back(
                TextRun{std::string(part), std::nullopt, std::nullopt, 0, current, item->id});
            glue = true;
          }
          break;
        }
        case ContentKind::embed:
          result.push_back(TextRun{{}, std::get<ContentEmbed>(item->content).embed, std::nullopt,
                                   0, current, item->id});
          glue = false;
          break;
        case ContentKind::type: {
          const ContentType& type = std::get<ContentType>(item->content);
          result.push_back(TextRun{{}, std::nullopt, item->id, type.type_ref, current, item->id});
          glue = false;
          break;
        }
        case ContentKind::format: {
          const ContentFormat* format = as_format(item->content);
          if (format != nullptr) {
            if (format->value.kind() == AnyKind::null) {
              attr_erase(current, format->key);
            } else {
              attr_set(current, format->key, format->value, doc()->memory_);
            }
          }
          glue = false;
          break;
        }
        default:
          glue = false;
          break;
      }
    }
    cursor = item->right;
  }
  return result;
}

std::vector<Any> TextRef::to_delta(const Snapshot* snapshot, const Snapshot* prev_snapshot,
                                   std::function<Any(std::string_view, ID)> compute_ychange) {
  // With no snapshot to look at, the walk is the plain one: everything visible is current.
  if (snapshot == nullptr && prev_snapshot == nullptr) {
    return to_delta();
  }
  std::vector<Any> ops;
  Doc* d = doc();
  if (d == nullptr) {
    return ops;
  }
  // toDelta packStr's at every ychange transition, so one run is exactly one operation, even beside
  // a run carrying the same attributes.
  for (const TextRun& run : snapshot_runs(snapshot, prev_snapshot, compute_ychange)) {
    ops.push_back(op_with("insert", run_value(run, d->memory_), run.attributes, d->memory_));
  }
  return ops;
}

std::vector<TextRun> TextRef::runs(const Snapshot* snapshot, const Snapshot* prev_snapshot) {
  if (snapshot == nullptr && prev_snapshot == nullptr) {
    return runs();
  }
  return snapshot_runs(snapshot, prev_snapshot, {});
}

// YText.toDelta's body with its snapshot arguments, as Yjs writes it: the outer visibility test,
// then one branch per content kind. toDelta's packStr calls are the flushes below, so every run is
// one operation of to_delta(snapshot, prev_snapshot).
std::vector<TextRun> TextRef::snapshot_runs(
    const Snapshot* snapshot, const Snapshot* prev_snapshot,
    const std::function<Any(std::string_view, ID)>& compute_ychange) {
  std::vector<TextRun> result;
  Doc* d = doc();
  if (d == nullptr) {
    return result;
  }
  // Yjs reads inside transact(doc, ..., 'cleanup'), whose cleanup merges the halves the splits left
  // behind: a read puts the store back the way it found it.
  const Doc::TransactionGuard transaction = d->transact();
  if (snapshot != nullptr) {
    split_snapshot_affected_structs(*d, *snapshot);
  }
  if (prev_snapshot != nullptr) {
    split_snapshot_affected_structs(*d, *prev_snapshot);
  }
  const Doc::Container* found = parent_.has_value() ? d->find_container(parent_, {})
                                                    : d->find_root(name_);
  if (found == nullptr) {
    return result;
  }
  std::pmr::memory_resource* memory = d->memory_;
  AnyMap current = map_with(memory);
  std::pmr::string pending(memory);
  ID pending_id{};
  bool pending_open = false;
  auto flush = [&]() {
    if (!pending.empty()) {
      result.push_back(TextRun{std::string(pending), std::nullopt, std::nullopt, 0, current,
                               pending_id});
      pending.clear();
    }
    pending_open = false;
  };
  Slot cursor = found->start;
  for (std::size_t steps = d->store_.slot_count(); cursor != no_slot && steps != 0; --steps) {
    const Item* item = d->store_.item_at_slot(cursor);
    if (item == nullptr) {
      break;
    }
    const bool at_snapshot = is_visible(*item, snapshot);
    const bool at_previous = prev_snapshot != nullptr && is_visible(*item, prev_snapshot);
    if (at_snapshot || at_previous) {
      switch (content_kind(item->content)) {
        case ContentKind::string: {
          const YChange change = ychange_transition(current, item->id, at_snapshot,
                                                    prev_snapshot != nullptr, at_previous);
          if (change != YChange::keep) {
            flush();
          }
          if (change == YChange::added || change == YChange::removed) {
            const std::string_view type = change == YChange::removed ? "removed" : "added";
            if (compute_ychange) {
              attr_set(current, "ychange", compute_ychange(type, item->id), memory);
            } else {
              mark_ychange(current, type, memory);
            }
          } else if (change == YChange::clear) {
            attr_erase(current, "ychange");
          }
          if (!pending_open) {
            pending_id = item->id;
            pending_open = true;
          }
          pending.append(std::get<ContentString>(item->content).text);
          break;
        }
        case ContentKind::embed:
          flush();
          result.push_back(TextRun{{}, std::get<ContentEmbed>(item->content).embed, std::nullopt,
                                   0, current, item->id});
          break;
        case ContentKind::type: {
          flush();
          const ContentType& type = std::get<ContentType>(item->content);
          result.push_back(TextRun{{}, std::nullopt, item->id, type.type_ref, current, item->id});
          break;
        }
        case ContentKind::format: {
          // A format item outside the snapshot changes nothing the reader saw then. Yjs asks with
          // `snapshot`, not the outer visibility test, so a null snapshot means "deleted".
          if (!is_visible(*item, snapshot)) {
            break;
          }
          flush();
          const ContentFormat* format = as_format(item->content);
          if (format != nullptr) {
            if (format->value.kind() == AnyKind::null) {
              attr_erase(current, format->key);
            } else {
              attr_set(current, format->key, format->value, memory);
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
  return result;
}

void TextRef::split_snapshot_affected_structs(Doc& doc, const Snapshot& snapshot) {
  for (const auto& [client, clock] : snapshot.sv.entries()) {
    if (clock < doc.store_.state_of(client)) {
      doc.split_at(ID{client, clock});
    }
  }
  // Yjs's iterateDeletedStructs splits at both ends of every deleted range.
  for (const std::uint64_t client : snapshot.ds.client_order()) {
    for (const DeleteRange& range : snapshot.ds.ranges(client)) {
      doc.split_at(ID{client, range.clock});
      const std::uint64_t end = std::uint64_t{range.clock} + range.len;
      if (end <= std::numeric_limits<std::uint32_t>::max()) {
        doc.split_at(ID{client, static_cast<std::uint32_t>(end)});
      }
    }
  }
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
  Slot cursor = box.start;
  for (std::size_t steps = doc.store_.slot_count(); cursor != no_slot && steps != 0; --steps) {
    const Item* item = doc.store_.item_at_slot(cursor);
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
  if (doc() == nullptr) {
    return Connection{};
  }
  return Connection{doc()->lifetime_, doc()->add_text_observer(parent_, name_, observer, context)};
}

#if YCPP_FEATURE_DEEP_OBSERVE
Connection TextRef::observe_deep(DeepObserver observer, void* context) {
  if (doc() == nullptr) {
    return Connection{};
  }
  return Connection{doc()->lifetime_, doc()->add_deep_observer(parent_, name_, observer, context)};
}
#endif

std::optional<RelativePosition> TextRef::sticky_index(std::size_t index,
                                                      std::int32_t assoc) const {
  return doc() == nullptr ? std::nullopt : doc()->relative_position(parent_, name_, index, assoc);
}

bool TextRef::same_as(const TextRef& other) const {
  return doc() == other.doc() && parent_ == other.parent_ && name_ == other.name_;
}
TextRef Doc::text(std::string_view root_name) {
  if (!utf8::is_valid(root_name)) {
    return TextRef{};
  }
  container_root(root_name).type_ref = text_ref;
  return TextRef{lifetime_, std::nullopt, root_name};
}

TextRef Doc::text_handle(std::optional<ID> parent, std::string_view name) {
  if (!utf8::is_valid(name)) {
    return TextRef{};
  }
  if (parent.has_value()) {
    container_item(*parent);
  } else {
    container_root(name).type_ref = text_ref;
  }
  return TextRef{lifetime_, parent, name};
}

void Doc::dispatch_text_changes(const TransactionState& state) {
  for (const ListChange& change : state.changed_lists) {
    // Transaction.js skips a type whose item this transaction deleted.
    if (change.parent.has_value()) {
      const Item* item = store_.item_at(*change.parent);
      if (item == nullptr || item->deleted) {
        continue;
      }
    }
    const Container* box = change.parent.has_value() ? find_container(change.parent, {})
                                                     : find_root(change.name);
    if (box == nullptr) {
      continue;
    }
    const std::vector<Any> delta = TextRef::delta(*this, *box, state.before, state.deletes);
    // A callback may observe or disconnect: dispatch over a snapshot, as Yjs does, and skip one
    // disconnected before its turn so a callback whose context was freed is never called.
    std::vector<TextObserverEntry> handlers;
    for (const TextObserverEntry& entry : text_observers_) {
      if (entry.parent == change.parent && entry.name == change.name && entry.handler != nullptr) {
        handlers.push_back(entry);
      }
    }
    // Holding the control block keeps it valid if a callback destroys the document.
    const std::shared_ptr<DocLifetime> lifetime = lifetime_;
    for (const TextObserverEntry& handler : handlers) {
      if (!observer_registered(handler.id)) {
        continue;
      }
      handler.handler(handler.context, delta);
      if (lifetime->doc == nullptr) {
        return;
      }
    }
  }
}

// YText.toJSON: the characters, with the formatting left to to_delta.
std::string Doc::text_value(std::optional<ID> parent, std::string_view name) const {
  std::string text;
  const Container* box = parent.has_value() ? find_container(parent, {}) : find_root(name);
  Slot cursor = box == nullptr ? no_slot : box->start;
  for (std::size_t steps = store_.slot_count(); cursor != no_slot && steps != 0; --steps) {
    const Item* item = store_.item_at_slot(cursor);
    if (item == nullptr) {
      break;
    }
    if (!item->deleted) {
      if (const auto* string = std::get_if<ContentString>(&item->content)) {
        text.append(string->text);
      }
    }
    cursor = item->right;
  }
  return text;
}

}
