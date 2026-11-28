// yjs/src/types/AbstractType.js: the list helpers (typeListGet, typeListInsertGenerics,
// typeListInsertGenericsAfter, typeListDelete, typeListSlice) and the ArraySearchMarker bookkeeping.

#include "ycpp/doc.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/content.hpp"
#include "ycpp/item.hpp"
#include "ycpp/store.hpp"
#include "ycpp/utf8.hpp"

namespace ycpp {

namespace {

// Yjs maxSearchMarker: a type keeps at most this many remembered positions.
constexpr std::size_t max_search_markers = 80;

// The last clock unit an item of `length` units starting at `start` occupies (Item.lastId).
ID tail_id(ID start, std::uint32_t length) {
  if (length <= 1) {
    return start;
  }
  return ID{start.client, static_cast<std::uint32_t>(start.clock + length - 1)};
}

bool visible(const Item& item) {
  return !item.deleted && content_countable(item.content);
}

// A marker remembers an id, not a slot: a merge frees the right-hand slot and the id still finds the
// struct that absorbed it.
std::optional<ID> id_of(const StructStore& store, Slot slot) {
  const Item* item = slot == no_slot ? nullptr : store.item_at_slot(slot);
  return item == nullptr ? std::nullopt : std::optional<ID>{item->id};
}

// Consecutive values share one ContentAny, as Yjs packs its jsonContent run; a binary value gets its
// own ContentBinary because a Uint8Array is not a JSON value.
std::pmr::vector<Content> pack(std::span<const Any> values, std::pmr::memory_resource* memory) {
  std::pmr::vector<Content> chunks(memory);
  std::pmr::vector<Any> run(memory);
  for (const Any& value : values) {
    if (value.kind() != AnyKind::binary) {
      run.push_back(value);
      continue;
    }
    if (!run.empty()) {
      chunks.push_back(Content{std::in_place_type<ContentAny>, std::move(run)});
      run = std::pmr::vector<Any>(memory);
    }
    const std::span<const byte> bytes = value.as_binary();
    chunks.push_back(Content{ContentBinary{std::pmr::vector<byte>(bytes.begin(), bytes.end(), memory)}});
  }
  if (!run.empty()) {
    chunks.push_back(Content{std::in_place_type<ContentAny>, std::move(run)});
  }
  return chunks;
}

}

Doc::Container& Doc::sequence_container(std::optional<ID> parent, std::string_view name) {
  return parent.has_value() ? container_item(*parent) : container_root(name);
}

const Doc::Container* Doc::find_sequence(std::optional<ID> parent, std::string_view name) const {
  return parent.has_value() ? find_container(parent, {}) : find_root(name);
}

std::size_t Doc::sequence_length(std::optional<ID> parent, std::string_view name) const {
  const Container* box = find_sequence(parent, name);
  return box == nullptr ? 0 : box->length;
}

std::optional<Any> Doc::content_element(const Content& content, std::uint32_t offset) const {
  switch (content_kind(content)) {
    case ContentKind::any: {
      const ContentAny& values = std::get<ContentAny>(content);
      return offset < values.size() ? std::optional<Any>(values[offset]) : std::nullopt;
    }
    case ContentKind::json: {
      const std::pmr::vector<Any>& values = std::get<ContentJson>(content).values;
      return offset < values.size() ? std::optional<Any>(values[offset]) : std::nullopt;
    }
    case ContentKind::string: {
      // ContentString.getContent() is the whole string as one element.
      const ContentString& value = std::get<ContentString>(content);
      return offset == 0 ? std::optional<Any>(Any{std::string_view(value.text)}) : std::nullopt;
    }
    case ContentKind::binary: {
      const ContentBinary& value = std::get<ContentBinary>(content);
      if (offset != 0) {
        return std::nullopt;
      }
      return Any{Binary{std::pmr::vector<byte>(value.bytes.begin(), value.bytes.end(), memory_)}};
    }
    case ContentKind::embed:
      return offset == 0 ? std::optional<Any>(std::get<ContentEmbed>(content).embed) : std::nullopt;
    case ContentKind::doc:
      // A subdocument is not an Any value; the caller sees the position as opaque.
      return std::nullopt;
    default:
      return std::nullopt;
  }
}

void Doc::overwrite_marker(SequenceMarker& marker, std::optional<ID> item, std::uint32_t index) const {
  marker.item = item;
  marker.index = index;
  marker.timestamp = ++marker_clock_;
}

void Doc::mark_position(const Container& box, std::optional<ID> item, std::uint32_t index) const {
  if (box.markers.size() < max_search_markers) {
    box.markers.push_back(SequenceMarker{item, index, ++marker_clock_});
    return;
  }
  SequenceMarker* oldest = &box.markers.front();
  for (SequenceMarker& marker : box.markers) {
    if (marker.timestamp < oldest->timestamp) {
      oldest = &marker;
    }
  }
  overwrite_marker(*oldest, item, index);
}

bool Doc::marker_taken(const Container& box, std::optional<ID> item, const SequenceMarker* skip) const {
  for (const SequenceMarker& marker : box.markers) {
    if (&marker != skip && marker.item == item) {
      return true;
    }
  }
  return false;
}

// A marker names its struct by id, because a merge frees the struct on its right; the slot saved
// with it makes the repair below a load once the id still sits there.
const Item* Doc::marker_item(const SequenceMarker& marker) const {
  if (!marker.item.has_value()) {
    return nullptr;
  }
  if (marker.slot != no_slot && struct_id(store_.at(marker.slot)) == *marker.item) {
    return store_.item_at_slot(marker.slot);
  }
  const std::optional<Slot> found = store_.locate(*marker.item);
  marker.slot = found.value_or(no_slot);
  return found.has_value() ? store_.item_at_slot(*found) : nullptr;
}

std::optional<Doc::MarkerPosition> Doc::find_marker(const Container& box, std::uint32_t index) const {
  if (box.start == no_slot || index == 0) {
    return std::nullopt;
  }
  SequenceMarker* nearest = nullptr;
  std::uint32_t nearest_distance = 0;
  for (SequenceMarker& marker : box.markers) {
    const std::uint32_t distance =
        index > marker.index ? index - marker.index : marker.index - index;
    if (nearest == nullptr || distance < nearest_distance) {
      nearest = &marker;
      nearest_distance = distance;
    }
  }
  Slot position = box.start;
  std::uint32_t start = 0;
  if (nearest != nullptr) {
    start = nearest->index;
    if (nearest->item.has_value()) {
      const Item* item = marker_item(*nearest);
      if (item == nullptr) {
        position = box.start;
        start = 0;
      } else {
        // A merge joins an item with its left neighbour, so a marker can point inside a struct that
        // no longer starts at that clock; the walk below needs a struct start.
        const std::uint32_t shift = nearest->item->clock - item->id.clock;
        if (shift != 0 && visible(*item)) {
          start = start > shift ? start - shift : 0;
        }
        position = nearest->slot;
      }
    }
    nearest->timestamp = ++marker_clock_;
  }

  for (std::size_t steps = store_.slot_count(); position != no_slot && steps != 0; --steps) {
    const Item* item = store_.item_at_slot(position);
    if (item == nullptr || item->right == no_slot || start >= index) {
      break;
    }
    if (visible(*item)) {
      const std::uint32_t length = content_length(item->content);
      if (index < start + length) {
        break;
      }
      start += length;
    }
    position = item->right;
  }

  for (std::size_t steps = store_.slot_count(); position != no_slot && steps != 0; --steps) {
    const Item* item = store_.item_at_slot(position);
    if (item == nullptr || item->left == no_slot || start <= index) {
      break;
    }
    position = item->left;
    const Item* previous = store_.item_at_slot(position);
    if (previous != nullptr && visible(*previous)) {
      start -= content_length(previous->content);
    }
  }

  // AbstractType.findMarker then walks left over the split halves of the same client. That walk only
  // keeps a marker on the left half of a split pair, and every struct of a locally edited list is
  // such a half: it would drag every marker back to the head of the run, which both loses the walk it
  // just did and makes the next search start from the head again. A marker id is re-located with its
  // shift below, so the position it names needs no such normalisation.

  // Yjs moves the nearest marker only when it landed within a 1/80th of the list of where the marker
  // already was (AbstractType.findMarker); comparing against the requested index would move it on
  // every search and keep a single marker alive.
  const std::uint32_t stored = nearest != nullptr ? nearest->index : 0;
  const std::uint32_t moved = stored > start ? stored - start : start - stored;
  if (nearest != nullptr && moved < box.length / max_search_markers) {
    overwrite_marker(*nearest, id_of(store_, position), start);
    return MarkerPosition{position, start};
  }
  mark_position(box, id_of(store_, position), start);
  return MarkerPosition{position, start};
}

void Doc::update_marker_changes(const Container& box, std::uint32_t index, std::int64_t delta) const {
  for (std::size_t slot = box.markers.size(); slot > 0; --slot) {
    SequenceMarker& marker = box.markers[slot - 1];
    if (delta > 0) {
      Slot cursor = no_slot;
      if (marker.item.has_value()) {
        const Item* first = marker_item(marker);
        cursor = first == nullptr ? no_slot : marker.slot;
      }
      for (std::size_t steps = store_.slot_count(); cursor != no_slot && steps != 0; --steps) {
        const Item* item = store_.item_at_slot(cursor);
        if (item == nullptr || visible(*item) || item->left == no_slot) {
          if (item == nullptr || item->left == no_slot) {
            cursor = no_slot;
          }
          break;
        }
        cursor = item->left;
        const Item* landed = store_.item_at_slot(cursor);
        if (landed == nullptr) {
          cursor = no_slot;
          break;
        }
        if (visible(*landed)) {
          // A marker that a remote change left behind can sit before the items it walked over.
          const std::uint32_t length = content_length(landed->content);
          marker.index = marker.index > length ? marker.index - length : 0;
        }
      }
      const Item* landed = cursor == no_slot ? nullptr : store_.item_at_slot(cursor);
      if (landed == nullptr) {
        box.markers.erase(box.markers.begin() + static_cast<std::ptrdiff_t>(slot - 1));
        continue;
      }
      // A marker that stayed on its item cannot newly collide with another one; only a move asks
      // whether the item it landed on is already marked (Yjs checks an item flag instead).
      if (landed->id != marker.item && marker_taken(box, landed->id, &marker)) {
        box.markers.erase(box.markers.begin() + static_cast<std::ptrdiff_t>(slot - 1));
        continue;
      }
      marker.item = landed->id;
      marker.slot = cursor;
    }
    if (index < marker.index || (delta > 0 && index == marker.index)) {
      const std::int64_t shifted = std::int64_t{marker.index} + delta;
      marker.index = shifted < std::int64_t{index} ? index : static_cast<std::uint32_t>(shifted);
    }
  }
}

bool Doc::insert_after(Container& box, Slot reference, std::span<const Any> values) {
  if (values.empty()) {
    return true;
  }
  // pack emits one struct per value at most, and a ContentAny run holds several values in one clock.
  if (!clock_room(values.size())) {
    return false;
  }
  // Item.write sends a struct's parent block only when both origins are absent, so the right
  // neighbour is read once, as typeListInsertGenericsAfter does.
  Slot right = box.start;
  std::uint32_t left_length = 0;
  std::optional<ID> left;
  if (reference != no_slot) {
    const Item* node = store_.item_at_slot(reference);
    if (node != nullptr) {
      right = node->right;
      left = node->id;
      left_length = content_length(node->content);
    }
  }
  const std::optional<ID> right_origin = id_of(store_, right);
  for (Content& chunk : pack(values, memory_)) {
    const std::uint32_t length = content_length(chunk);
    const ID id{client_id_, store_.state_of(client_id_)};
    Item item{};
    item.id = id;
    if (left.has_value()) {
      item.origin = tail_id(*left, left_length);
    }
    item.right_origin = right_origin;
    item.parent = box.parent.has_value() ? Parent{ParentItem{*box.parent}} : Parent{ParentKey{box.name}};
    item.content = std::move(chunk);
    integrate(std::move(item));
    left = id;
    left_length = length;
  }
  return true;
}

void Doc::erase_into(Container& box, std::uint32_t index, std::uint32_t length) {
  const std::uint32_t start_index = index;
  const std::uint32_t start_length = length;
  Slot node = box.start;
  if (const std::optional<MarkerPosition> marker = find_marker(box, index)) {
    node = marker->item;
    index = index > marker->index ? index - marker->index : 0;
  }

  for (std::size_t steps = store_.slot_count(); node != no_slot && index > 0 && steps != 0; --steps) {
    const Item* item = store_.item_at_slot(node);
    if (item == nullptr) {
      break;
    }
    Slot next = item->right;
    if (visible(*item)) {
      const std::uint32_t item_length = content_length(item->content);
      if (index < item_length) {
        const ID right_id{item->id.client, static_cast<std::uint32_t>(item->id.clock + index)};
        next = split_at(right_id).value_or(no_slot);
        index = 0;
      } else {
        index -= item_length;
      }
    }
    node = next;
  }

  while (length > 0 && node != no_slot) {
    const Item* item = store_.item_at_slot(node);
    if (item == nullptr) {
      break;
    }
    if (item->deleted) {
      node = item->right;
      continue;
    }
    const ID item_id = item->id;
    const std::uint32_t item_length = content_length(item->content);
    const std::uint32_t take = std::min(length, item_length);
    Slot next = item->right;
    if (take < item_length) {
      const ID right_id{item_id.client, static_cast<std::uint32_t>(item_id.clock + take)};
      next = split_at(right_id).value_or(no_slot);
    }
    delete_range(item_id, take);
    length -= take;
    node = next;
  }

  update_marker_changes(box, start_index, -static_cast<std::int64_t>(start_length - length));
}

bool Doc::sequence_insert(std::optional<ID> parent, std::string_view name, std::size_t index,
                         std::span<const Any> values) {
  // A root name is written to the wire, and every value has to survive a reload: both go through the
  // same check a map write does, so no local write can poison a document.
  if (!parent.has_value() && !utf8::is_valid(name)) {
    return false;
  }
  for (const Any& value : values) {
    if (any_writable(value, max_any_depth).has_value()) {
      return false;
    }
  }
  Container& box = sequence_container(parent, name);
  if (index > box.length) {
    return false;
  }
  if (!clock_room(values.size())) {
    return false;
  }
  begin_local();
  if (index == 0) {
    update_marker_changes(box, 0, static_cast<std::int64_t>(values.size()));
    const bool inserted = insert_after(box, no_slot, values);
    finish_local();
    return inserted;
  }

  const std::uint32_t start_index = static_cast<std::uint32_t>(index);
  const Slot node = sequence_position(box, start_index);
  update_marker_changes(box, start_index, static_cast<std::int64_t>(values.size()));
  const bool inserted = insert_after(box, node, values);
  finish_local();
  return inserted;
}

// The item an insert at index goes after: the walk typeListInsertGenerics does, splitting the item
// the index falls inside so the new item starts on a boundary.
Slot Doc::sequence_position(Container& box, std::uint32_t index) {
  std::uint32_t remaining = index;
  Slot node = box.start;
  if (const std::optional<MarkerPosition> marker = find_marker(box, remaining)) {
    node = marker->item;
    remaining = remaining > marker->index ? remaining - marker->index : 0;
    if (remaining == 0) {
      // Item.prev: step to the previous item that is not deleted, so the walk below starts on
      // something a reader can see.
      const Item* found = store_.item_at_slot(node);
      node = found == nullptr ? no_slot : found->left;
      for (std::size_t steps = store_.slot_count(); node != no_slot && steps != 0; --steps) {
        const Item* previous = store_.item_at_slot(node);
        if (previous == nullptr) {
          node = no_slot;
          break;
        }
        if (!previous->deleted) {
          if (visible(*previous)) {
            remaining += content_length(previous->content);
          }
          break;
        }
        node = previous->left;
      }
    }
  }

  for (std::size_t steps = store_.slot_count(); node != no_slot && steps != 0; --steps) {
    const Item* item = store_.item_at_slot(node);
    if (item == nullptr) {
      break;
    }
    if (visible(*item)) {
      const std::uint32_t length = content_length(item->content);
      if (remaining <= length) {
        if (remaining < length) {
          split_at(ID{item->id.client, static_cast<std::uint32_t>(item->id.clock + remaining)});
        }
        break;
      }
      remaining -= length;
    }
    node = item->right;
  }
  return node;
}

std::optional<ID> Doc::insert_content(Container& box, std::size_t index, Content content) {
  if (index > box.length || !clock_room(content_length(content))) {
    return std::nullopt;
  }
  begin_local();
  Slot reference = no_slot;
  if (index == 0) {
    update_marker_changes(box, 0, static_cast<std::int64_t>(content_length(content)));
  } else {
    reference = sequence_position(box, static_cast<std::uint32_t>(index));
    update_marker_changes(box, static_cast<std::uint32_t>(index),
                          static_cast<std::int64_t>(content_length(content)));
  }
  const ID id{client_id_, store_.state_of(client_id_)};
  Slot right = box.start;
  std::optional<ID> origin;
  if (const Item* node = store_.item_at_slot(reference)) {
    right = node->right;
    origin = ID{node->id.client, static_cast<std::uint32_t>(node->id.clock +
                                                            content_length(node->content) - 1)};
  }
  std::optional<ID> right_origin;
  if (const Item* node = store_.item_at_slot(right)) {
    right_origin = node->id;
  }
  Item item{};
  item.id = id;
  item.origin = origin;
  item.right_origin = right_origin;
  item.parent = box.parent.has_value() ? Parent{ParentItem{*box.parent}} : Parent{ParentKey{box.name}};
  item.content = std::move(content);
  integrate(std::move(item));
  finish_local();
  return id;
}

bool Doc::sequence_erase(std::optional<ID> parent, std::string_view name, std::size_t index,
                         std::size_t length) {
  Container& box = sequence_container(parent, name);
  if (index > box.length || length > box.length - index) {
    return false;
  }
  if (length == 0) {
    return true;
  }
  begin_local();
  erase_into(box, static_cast<std::uint32_t>(index), static_cast<std::uint32_t>(length));
  finish_local();
  return true;
}

std::optional<Doc::SequenceElement> Doc::sequence_element(std::optional<ID> parent,
                                                          std::string_view name,
                                                          std::size_t index) const {
  const Container* box = find_sequence(parent, name);
  if (box == nullptr) {
    return std::nullopt;
  }
  std::uint32_t remaining = static_cast<std::uint32_t>(index);
  Slot node = box->start;
  if (const std::optional<MarkerPosition> marker = find_marker(*box, remaining)) {
    node = marker->item;
    remaining = remaining > marker->index ? remaining - marker->index : 0;
  }
  for (std::size_t steps = store_.slot_count(); node != no_slot && steps != 0; --steps) {
    const Item* item = store_.item_at_slot(node);
    if (item == nullptr) {
      return std::nullopt;
    }
    if (visible(*item)) {
      const std::uint32_t length = content_length(item->content);
      if (remaining < length) {
        return SequenceElement{item, remaining};
      }
      remaining -= length;
    }
    node = item->right;
  }
  return std::nullopt;
}

std::optional<Any> Doc::sequence_get(std::optional<ID> parent, std::string_view name,
                                     std::size_t index) const {
  const std::optional<SequenceElement> element = sequence_element(parent, name, index);
  if (!element.has_value()) {
    return std::nullopt;
  }
  // A nested type is one element: it reads back as a snapshot of its contents, as Y.Map and Y.Array
  // do, not as an opaque value.
  return content_kind(element->item->content) == ContentKind::type
             ? item_any(*element->item)
             : content_element(element->item->content, element->offset);
}

std::vector<Any> Doc::sequence_slice(std::optional<ID> parent, std::string_view name,
                                     std::ptrdiff_t start, std::ptrdiff_t end) const {
  const Container* box = find_sequence(parent, name);
  if (box == nullptr) {
    return {};
  }
  const std::ptrdiff_t length = box->length;
  std::ptrdiff_t from = start < 0 ? length + start : start;
  const std::ptrdiff_t to = end < 0 ? length + end : end;
  std::ptrdiff_t remaining = std::min(to, length) - from;
  std::vector<Any> result;
  Slot node = box->start;
  for (std::size_t steps = store_.slot_count(); node != no_slot && remaining > 0 && steps != 0; --steps) {
    const Item* item = store_.item_at_slot(node);
    if (item == nullptr) {
      break;
    }
    if (visible(*item)) {
      const std::ptrdiff_t item_length = content_length(item->content);
      if (item_length <= from) {
        from -= item_length;
      } else {
        // typeListSlice starts at a negative offset when `start` reaches past the head, and reads
        // undefined for it, which JSON renders as null.
        const bool nested = content_kind(item->content) == ContentKind::type;
        for (std::ptrdiff_t offset = from; offset < item_length && remaining > 0;
             ++offset, --remaining) {
          if (offset < 0) {
            result.push_back(Any{});
          } else if (std::optional<Any> element =
                         nested ? item_any(*item)
                                : content_element(item->content,
                                                  static_cast<std::uint32_t>(offset))) {
            result.push_back(std::move(*element));
          }
        }
        from = 0;
      }
    }
    node = item->right;
  }
  return result;
}

}
