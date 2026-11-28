// yjs/src/structs/Item.js (getMissing, integrate, delete) and yjs/src/utils/encoding.js integrateStructs
#include "ycpp/doc.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "ycpp/content.hpp"
#include "ycpp/item.hpp"
#include "ycpp/store.hpp"
#include "ycpp/utf8.hpp"

namespace ycpp {

namespace {

// Yjs asks `itemsBeforeOrigin.has(getItem(store, o.origin))`: the struct that *contains* the
// origin clock, which is not always one that starts there once structs have merged.
bool holds_covering(const StructStore& store, const IdSet& ids, ID clock) {
  const std::optional<Slot> slot = store.locate(clock);
  return slot.has_value() && ids.contains(struct_id(store.at(*slot)));
}

struct Utf16Cut {
  std::size_t before = 0;
  std::size_t after = 0;
  bool inside = false;
};

// Walks code points from `index`, with `seen` units already counted. Only the window around a split
// gets here: the bulk of the string is counted by utf8::utf16_length.
Utf16Cut scalar_cut(std::string_view text, std::size_t index, std::uint32_t seen,
                    std::uint32_t units) {
  while (index < text.size()) {
    if (seen == units) {
      return Utf16Cut{index, index, false};
    }
    const utf8::Decoded decoded = utf8::next(text, index);
    if (decoded.width == 0) {
      break;
    }
    const std::uint32_t width = decoded.well_formed && decoded.code_point > 0xFFFF ? 2 : 1;
    if (seen + width > units) {
      return Utf16Cut{index, index + decoded.width, true};
    }
    seen += width;
    index += decoded.width;
  }
  return Utf16Cut{text.size(), text.size(), false};
}

// Where a UTF-16 index falls in a UTF-8 string. `inside` means the index sits between the two
// halves of a surrogate pair, which ContentString.splice repairs with U+FFFD on both sides.
Utf16Cut utf16_cut(std::string_view text, std::uint32_t units) {
  // A zero cut is the start of the string, not a split inside the first code point.
  if (units == 0) {
    return Utf16Cut{0, 0, false};
  }
  // Counting whole ranges with the helper is a byte loop (vectorised with -Dsimd) instead of a
  // call per code point; the window halves each step, so the whole walk stays linear in the bytes.
  std::size_t low = 0;
  std::size_t high = text.size();
  std::uint32_t seen = 0;
  while (high - low > 16) {
    std::size_t mid = low + (high - low) / 2;
    while (mid > low && (static_cast<unsigned char>(text[mid]) & 0xC0) == 0x80) {
      --mid;
    }
    if (mid == low) {
      break;
    }
    const std::optional<std::uint32_t> count = utf8::utf16_length(text.substr(low, mid - low));
    if (!count.has_value()) {
      // Ill-formed bytes: the decoder never stores them, so walk them the way the byte count does.
      return scalar_cut(text, 0, 0, units);
    }
    if (seen + *count <= units) {
      seen += *count;
      low = mid;
    } else {
      high = mid;
    }
  }
  return scalar_cut(text, low, seen, units);
}

template <class T>
std::pmr::vector<T> copy_head(const std::pmr::vector<T>& values, std::size_t count,
                              std::pmr::memory_resource* memory) {
  const std::size_t end = std::min(count, values.size());
  return std::pmr::vector<T>(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(end),
                             memory);
}

template <class T>
std::pmr::vector<T> copy_tail(const std::pmr::vector<T>& values, std::size_t from,
                              std::pmr::memory_resource* memory) {
  const std::size_t start = std::min(from, values.size());
  return std::pmr::vector<T>(values.begin() + static_cast<std::ptrdiff_t>(start), values.end(),
                             memory);
}

std::pmr::vector<Any> copy_head(const ContentAny& values, std::size_t count,
                                std::pmr::memory_resource* memory) {
  const std::size_t end = std::min(count, values.size());
  std::pmr::vector<Any> head(memory);
  head.reserve(end);
  for (std::size_t index = 0; index < end; ++index) {
    head.push_back(values[index]);
  }
  return head;
}

std::pmr::vector<Any> copy_tail(const ContentAny& values, std::size_t from,
                                std::pmr::memory_resource* memory) {
  const std::size_t start = std::min(from, values.size());
  std::pmr::vector<Any> tail(memory);
  tail.reserve(values.size() - start);
  for (std::size_t index = start; index < values.size(); ++index) {
    tail.push_back(values[index]);
  }
  return tail;
}

// Item.getMissing collects an item whose left or right neighbour is a GC struct.
bool neighbour_gc(const StructStore& store, ID id) {
  const std::optional<Slot> slot = store.locate(id);
  return slot.has_value() && std::holds_alternative<Gc>(store.at(*slot));
}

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

ID last_id(const Item& item) {
  const std::uint32_t length = content_length(item.content);
  if (length <= 1) {
    return item.id;
  }
  return ID{item.id.client, static_cast<std::uint32_t>(item.id.clock + length - 1)};
}

}

Content content_prefix(const Content& content, std::uint32_t len, std::pmr::memory_resource* memory) {
  switch (content_kind(content)) {
    case ContentKind::deleted:
      return Content{ContentDeleted{len}};
    case ContentKind::string: {
      const auto& value = std::get<ContentString>(content);
      const Utf16Cut cut = utf16_cut(value.text, len);
      std::pmr::string head(value.text.substr(0, cut.before), memory);
      if (cut.inside) {
        head.append("\xEF\xBF\xBD");
      }
      return Content{ContentString{std::move(head), len}};
    }
    case ContentKind::json:
      return Content{ContentJson{copy_head(std::get<ContentJson>(content).values, len, memory)}};
    case ContentKind::any:
      return Content{std::in_place_type<ContentAny>,
                     copy_head(std::get<ContentAny>(content), len, memory)};
    default:
      return content;
  }
}

Content content_suffix(const Content& content, std::uint32_t from, std::pmr::memory_resource* memory) {
  switch (content_kind(content)) {
    case ContentKind::deleted:
      return Content{ContentDeleted{std::get<ContentDeleted>(content).len - from}};
    case ContentKind::string: {
      const auto& value = std::get<ContentString>(content);
      const Utf16Cut cut = utf16_cut(value.text, from);
      std::pmr::string tail(memory);
      if (cut.inside) {
        tail.append("\xEF\xBF\xBD");
      }
      tail.append(value.text.substr(cut.after));
      return Content{ContentString{std::move(tail), value.utf16_length - from}};
    }
    case ContentKind::json:
      return Content{ContentJson{copy_tail(std::get<ContentJson>(content).values, from, memory)}};
    case ContentKind::any:
      return Content{std::in_place_type<ContentAny>,
                     copy_tail(std::get<ContentAny>(content), from, memory)};
    default:
      return content;
  }
}

std::string utf16_tail(std::string_view text, std::uint32_t units) {
  const Utf16Cut cut = utf16_cut(text, units);
  std::string tail;
  if (cut.inside) {
    tail.append("\xEF\xBF\xBD");
  }
  tail.append(text.substr(cut.after));
  return tail;
}

Doc::Container& Doc::container_root(std::string_view name) {
  if (Container* existing = find_container(std::nullopt, name)) {
    return *existing;
  }
  add_container(std::nullopt, name);
  return *containers_.back();
}

Doc::Container& Doc::container_item(ID parent) {
  Container* box = find_container(parent, {});
  if (box == nullptr) {
    add_container(parent, {});
    box = containers_.back().get();
  }
  // A nested type's kind is the ContentType item that holds it; reading it here keeps every caller
  // (handles, updates, sequences) from having to pass it again.
  if (const Item* item = store_.item_at(parent); item != nullptr) {
    if (const auto* type = std::get_if<ContentType>(&item->content)) {
      box->type_ref = type->type_ref;
    }
  }
  return *box;
}

void Doc::add_container(std::optional<ID> parent, std::string_view name) {
  containers_.push_back(std::make_unique<Container>(Container{
      parent, keys_.intern(name), no_slot, KeyIndex(&keys_, memory_), 0, 0,
      std::pmr::vector<SequenceMarker>(memory_)}));
  // The table holds container indices, so it survives containers_ moving; a rehash asks each
  // container for its own key again.
  container_table_.reserve(containers_.size(), [this](std::size_t index) {
    const Container& box = *containers_[index];
    return box.parent.has_value() ? hash_id(*box.parent) : hash_text(box.name);
  });
  container_table_.insert(parent.has_value() ? hash_id(*parent) : hash_text(name),
                          containers_.size() - 1);
}

namespace {

std::uint64_t container_hash(std::optional<ID> parent, std::string_view name) {
  return parent.has_value() ? hash_id(*parent) : hash_text(name);
}

}

Doc::Container* Doc::find_container(std::optional<ID> parent, std::string_view name) {
  return const_cast<Container*>(std::as_const(*this).find_container(parent, name));
}

const Doc::Container* Doc::find_container(std::optional<ID> parent, std::string_view name) const {
  if (last_container_ != nullptr && last_container_parent_ == parent &&
      last_container_name_.data() == name.data() && last_container_name_.size() == name.size()) {
    return last_container_;
  }
  const std::size_t index =
      container_table_.probe(container_hash(parent, name), [&](std::size_t candidate) {
    const Container& box = *containers_[candidate];
    return parent.has_value() ? box.parent == parent
                              : (!box.parent.has_value() && box.name == name);
  });
  if (index == IndexTable::npos) {
    return nullptr;
  }
  // Remembered as the container states itself, not as the caller spelled it: the next lookup of the
  // same container holds its interned name and matches on the pointer.
  const Container& box = *containers_[index];
  last_container_ = &box;
  last_container_parent_ = box.parent;
  last_container_name_ = box.name;
  return last_container_;
}

const Doc::Container* Doc::find_root(std::string_view name) const {
  return find_container(std::nullopt, name);
}

void Doc::set_key(Container& box, std::string_view key, ID id) {
  note_key_change(box.parent, box.name, key);
  box.keys.assign(key, id);
}

// The leftmost item of the run holding `key`: Yjs's `parent._map.get(key)` then `while (o.left)`.
std::optional<Slot> Doc::key_head(const Container& box, std::string_view key) const {
  const ID* current = box.keys.find(key);
  if (current == nullptr) {
    return std::nullopt;
  }
  std::optional<Slot> head = store_.locate(*current);
  for (std::size_t steps = store_.slot_count(); head.has_value() && steps != 0; --steps) {
    const Item* node = store_.item_at_slot(*head);
    if (node == nullptr || node->left == no_slot) {
      break;
    }
    head = node->left;
  }
  return head;
}

std::optional<ID> Doc::missing_id(const Item& item) const {
  if (item.origin.has_value() && item.origin->client != item.id.client &&
      item.origin->clock >= store_.state_of(item.origin->client)) {
    return item.origin;
  }
  if (item.right_origin.has_value() && item.right_origin->client != item.id.client &&
      item.right_origin->clock >= store_.state_of(item.right_origin->client)) {
    return item.right_origin;
  }
  if (const auto* parent = std::get_if<ParentItem>(&item.parent)) {
    if (parent->id.client != item.id.client &&
        parent->id.clock >= store_.state_of(parent->id.client)) {
      return parent->id;
    }
  }
  return std::nullopt;
}

std::optional<std::uint64_t> Doc::missing_client(const Item& item) const {
  const std::optional<ID> missing = missing_id(item);
  return missing.has_value() ? std::optional<std::uint64_t>{missing->client} : std::nullopt;
}

std::optional<Slot> Doc::split_at(ID id) {
  const std::optional<Slot> found = store_.locate(id);
  if (!found.has_value()) {
    return std::nullopt;
  }
  const Slot slot = *found;
  const Item* item = store_.item_at_slot(slot);
  if (item == nullptr) {
    return std::nullopt;
  }
  if (item->id == id) {
    return slot;
  }
  const std::uint32_t length = content_length(item->content);
  const std::uint32_t diff = id.clock - item->id.clock;
  if (diff >= length) {
    return std::nullopt;
  }

  note_touched(ID{item->id.client, id.clock});
  const std::optional<ID> parent = item_parent_id(*item);
  const std::string_view name = item_root_key(*item);
  const Slot next = item->right;
  const bool is_key_value = item->parent_sub.has_value();
  const std::string_view key = item->parent_sub.value_or(std::string_view{});

  Item right = *item;
  right.id = id;
  right.origin = ID{item->id.client, static_cast<std::uint32_t>(id.clock - 1)};
  // splitItem shifts the redone link into the right half; the left half keeps pointing at the same
  // item, which is now the first character only.
  const ID* redone = redone_of(item->id);
  const ID shifted_redone =
      redone == nullptr ? ID{}
                        : ID{redone->client, static_cast<std::uint32_t>(redone->clock + diff)};
  right.content = content_suffix(item->content, diff, memory_);
  right.left = slot;
  right.right = next;
  Content head_content = content_prefix(item->content, diff, memory_);

  const Slot right_slot = store_.insert(std::move(right));
  if (redone != nullptr) {
    set_redone(id, shifted_redone);
  }
  Item* head = store_.item_at_slot(slot);
  head->content = std::move(head_content);
  head->right = right_slot;
  if (next != no_slot) {
    if (Item* neighbour = store_.item_at_slot(next)) {
      neighbour->left = right_slot;
    }
  }
  if (is_key_value) {
    if (Container* box = find_container(parent, name)) {
      if (const ID* current = box->keys.find(key); current != nullptr && *current == head->id) {
        box->keys.assign(key, id);
      }
    }
  }
  return right_slot;
}

std::optional<Slot> Doc::clean_end(ID id) {
  const std::optional<Slot> found = store_.locate(id);
  if (!found.has_value()) {
    return std::nullopt;
  }
  split_at(ID{id.client, static_cast<std::uint32_t>(id.clock + 1)});
  return found;
}

Slot Doc::integrate_gc(Item item) {
  const Slot slot = store_.insert(Gc{item.id, content_length(item.content)});
  invalidate_deletes();
  return slot;
}

// An item read off the wire points at its update's key pool, which dies with the update; a stored
// item has to point at the document's own.
void Doc::adopt_keys(Item& item) {
  if (auto* key = std::get_if<ParentKey>(&item.parent)) {
    key->key = keys_.intern(key->key);
  }
  if (item.parent_sub.has_value()) {
    item.parent_sub = keys_.intern(*item.parent_sub);
  }
}

void Doc::adopt_keys(Struct& value) {
  if (Item* item = std::get_if<Item>(&value)) {
    adopt_keys(*item);
  }
}

bool Doc::clock_room(std::uint64_t length) const {
  return std::uint64_t{store_.state_of(client_id_)} + length <= 0xffffffffull;
}

Slot Doc::integrate(Item item) {
  // Local writers refuse before they get here and the decoder refuses clocks past the space, so this
  // only keeps a caller that missed a guard from storing a struct the wire cannot carry.
  if (std::uint64_t{item.id.clock} + content_length(item.content) > 0xffffffffull) {
    return no_slot;
  }
  std::optional<Slot> left;
  std::optional<Slot> right;
  if (item.origin.has_value()) {
    left = clean_end(*item.origin);
  }
  if (item.right_origin.has_value()) {
    right = split_at(*item.right_origin);
  }

  // Item.getMissing: a struct written without a parent block takes it from a neighbour, and a
  // neighbour that is gone (GC) takes the struct with it.
  const Item* origin_item = left.has_value() ? store_.item_at_slot(*left) : nullptr;
  const Item* right_origin_item = right.has_value() ? store_.item_at_slot(*right) : nullptr;
  if ((left.has_value() && origin_item == nullptr) ||
      (right.has_value() && right_origin_item == nullptr)) {
    return integrate_gc(std::move(item));
  }
  if (std::holds_alternative<std::monostate>(item.parent)) {
    const Item* neighbour = origin_item != nullptr ? origin_item : right_origin_item;
    if (neighbour == nullptr) {
      return integrate_gc(std::move(item));
    }
    item.parent = neighbour->parent;
    item.parent_sub = neighbour->parent_sub;
  }

  const std::optional<ID> parent_id = item_parent_id(item);
  Container* box = nullptr;
  if (parent_id.has_value()) {
    const Item* parent_item = store_.item_at(*parent_id);
    // Item.getMissing: a parent that was collected no longer holds a type, so its children are
    // garbage too.
    if (parent_item == nullptr || content_kind(parent_item->content) != ContentKind::type) {
      return integrate_gc(std::move(item));
    }
    box = &container_item(*parent_id);
  } else if (std::holds_alternative<ParentKey>(item.parent)) {
    box = &container_root(item_root_key(item));
  } else {
    return integrate_gc(std::move(item));
  }

  const bool is_key_value = item.parent_sub.has_value();
  if (!is_key_value) {
    const bool formats = content_kind(item.content) == ContentKind::format;
    if (formats) {
      // ContentFormat.integrate: a list that has ever held a format can keep redundant ones.
      box->has_formatting = true;
    }
    note_list_change(box->parent, box->name);
    if (applying_remote()) {
      // AbstractType._callObserver: a remote change clears the markers it may have invalidated.
      box->markers.clear();
      if (box->has_formatting) {
        current_state().need_formatting_cleanup = true;
      }
    }
  }

  // Item.getMissing turns an item next to collected content into garbage as well.
  if ((item.origin.has_value() && neighbour_gc(store_, *item.origin)) ||
      (item.right_origin.has_value() && neighbour_gc(store_, *item.right_origin))) {
    return integrate_gc(std::move(item));
  }
  const Slot head =
      is_key_value ? key_head(*box, *item.parent_sub).value_or(no_slot) : box->start;

  const Item* cursor_left = left.has_value() ? store_.item_at_slot(*left) : nullptr;
  const Item* cursor_right = right.has_value() ? store_.item_at_slot(*right) : nullptr;
  const Slot right_slot = right.value_or(no_slot);
  const bool misplaced =
      (cursor_left == nullptr && (cursor_right == nullptr || cursor_right->left != no_slot)) ||
      (cursor_left != nullptr && cursor_left->right != right_slot);
  if (misplaced) {
    Slot cursor = cursor_left != nullptr ? cursor_left->right : head;
    IdSet before_origin(memory_);
    IdSet conflicting(memory_);
    while (cursor != no_slot && cursor != right_slot) {
      const Item* other = store_.item_at_slot(cursor);
      if (other == nullptr) {
        break;
      }
      before_origin.add(other->id);
      conflicting.add(other->id);
      if (item.origin == other->origin) {
        if (other->id.client < item.id.client) {
          left = cursor;
          conflicting.clear();
        } else if (item.right_origin == other->right_origin) {
          break;
        }
      } else if (other->origin.has_value() &&
                 holds_covering(store_, before_origin, *other->origin)) {
        if (!holds_covering(store_, conflicting, *other->origin)) {
          left = cursor;
          conflicting.clear();
        }
      } else {
        break;
      }
      cursor = other->right;
    }
  }

  const Item* left_node = left.has_value() ? store_.item_at_slot(*left) : nullptr;
  const Slot next = left_node != nullptr ? left_node->right : head;
  item.left = left.value_or(no_slot);
  item.right = next;

  const Item* parent = parent_id.has_value() ? store_.item_at(*parent_id) : nullptr;
  const bool parent_deleted = parent != nullptr && parent->deleted;
  const bool not_key_value = is_key_value && next != no_slot;
  const bool already_deleted = content_kind(item.content) == ContentKind::deleted;
  const bool counts = !is_key_value && !already_deleted && content_countable(item.content);
  const std::uint32_t length = content_length(item.content);
  const ID inserted = item.id;
  const std::string_view sub = item.parent_sub.value_or(std::string_view{});
  const std::optional<Slot> inserted_left = left;
  const Slot slot = store_.insert(std::move(item));

  // The neighbours only learn the new slot once it exists, and the insert may have moved the arena,
  // so every pointer is looked up again here.
  if (inserted_left.has_value()) {
    if (Item* head_node = store_.item_at_slot(*inserted_left)) {
      head_node->right = slot;
    }
  } else if (!is_key_value) {
    box->start = slot;
  }

  if (next != no_slot) {
    if (Item* right_node = store_.item_at_slot(next)) {
      right_node->left = slot;
    }
  } else if (is_key_value) {
    // Every live key value counts one key and every deletion of a live one takes it back: a
    // replacement installs its value before deleting the one it replaces, so the two cancel and the
    // count follows the value the key index names. A tombstone value arrives already deleted and is
    // never counted.
    if (!already_deleted) {
      ++box->key_count;
    }
    set_key(*box, sub, inserted);
    if (inserted_left.has_value()) {
      const Item* loser = store_.item_at_slot(*inserted_left);
      const std::uint32_t loser_length = loser != nullptr ? content_length(loser->content) : 1;
      const ID loser_id = loser != nullptr ? loser->id : inserted;
      delete_range(loser_id, loser_length);
    }
  }

  // Item.integrate: only a visible list item adds to its type's length.
  if (counts) {
    box->length += length;
  }

  // ContentDeleted.integrate records its range in the delete set and marks the item deleted.
  if (parent_deleted || not_key_value || already_deleted) {
    delete_range(inserted, length);
  }
#if YCPP_FEATURE_SUBDOC
  // ContentDoc.integrate: the document learns which item holds it and reports itself to the
  // transaction that added it.
  if (const Item* stored = store_.item_at_slot(slot); stored != nullptr) {
    if (const ContentDoc* content = as_doc(stored->content);
        content != nullptr && content->doc != nullptr) {
      const std::shared_ptr<Doc> subdoc = content->doc;
      subdoc->parent_item_ = inserted;
      subdoc->parent_lifetime_ = lifetime_;
      note_subdoc_added(subdoc);
      if (subdoc->should_load_) {
        note_subdoc_loaded(subdoc);
      }
    }
  }
#endif
  return slot;
}

void Doc::collect_children(ID parent, std::pmr::vector<ID>& ids) {
  const Container* box = find_container(parent, {});
  if (box == nullptr) {
    return;
  }
  Slot cursor = box->start;
  for (std::size_t steps = store_.slot_count(); cursor != no_slot && steps != 0; --steps) {
    const Item* item = store_.item_at_slot(cursor);
    if (item == nullptr) {
      break;
    }
    ids.push_back(item->id);
    cursor = item->right;
  }
  for (const KeyIndex::Entry& entry : box->keys.entries()) {
    Slot value = store_.slot_of(entry.id);
    for (std::size_t steps = store_.slot_count(); value != no_slot && steps != 0; --steps) {
      const Item* item = store_.item_at_slot(value);
      if (item == nullptr) {
        break;
      }
      ids.push_back(item->id);
      value = item->left;
    }
  }
}

void Doc::append_children(ID parent, std::pmr::vector<std::pair<ID, std::uint32_t>>& spans) {
  std::pmr::vector<ID> ids(memory_);
  collect_children(parent, ids);
  for (const ID& id : ids) {
    const Item* item = store_.item_at(id);
    if (item != nullptr) {
      spans.emplace_back(id, content_length(item->content));
    }
  }
}

void Doc::clear_container(ID parent) {
  if (Container* box = find_container(parent, {})) {
    box->start = no_slot;
    box->keys.clear();
    box->key_count = 0;
  }
}

// Item.delete and Item.integrate keep their type's length in step with what a reader can see.
void Doc::adjust_length(const Item& item, std::int64_t delta) {
  if (item.parent_sub.has_value()) {
    return;
  }
  const std::optional<ID> parent = item_parent_id(item);
  Container* box = parent.has_value() ? find_container(parent, {})
                                      : find_container(std::nullopt, item_root_key(item));
  if (box == nullptr) {
    return;
  }
  const std::int64_t updated = std::int64_t{box->length} + delta;
  box->length = static_cast<std::uint32_t>(updated < 0 ? 0 : updated);
}

bool Doc::delete_span(ID id, std::uint32_t len,                      std::pmr::vector<std::pair<ID, std::uint32_t>>& pending) {
  bool changed = false;
  std::uint64_t position = id.clock;
  const std::uint64_t end = std::uint64_t{id.clock} + len;
  while (position < end) {
    std::optional<Slot> slot = store_.locate(ID{id.client, static_cast<std::uint32_t>(position)});
    if (!slot.has_value()) {
      break;
    }
    const ID start = struct_id(store_.at(*slot));
    const std::uint32_t length = struct_length(store_.at(*slot));
    // readAndApplyDeleteSet splits only a live item at the range edge and steps over anything
    // already deleted or collected, so a range that starts inside a Gc still deletes what follows.
    Item* live = store_.item_at_slot(*slot);
    if (live == nullptr || live->deleted) {
      position = std::uint64_t{start.clock} + length;
      continue;
    }
    if (start.clock < position) {
      if (!split_at(ID{id.client, static_cast<std::uint32_t>(position)}).has_value()) {
        break;
      }
      continue;
    }
    if (position + length > end) {
      split_at(ID{id.client, static_cast<std::uint32_t>(end)});
    }
    slot = store_.locate(ID{id.client, static_cast<std::uint32_t>(position)});
    Item* item = slot.has_value() ? store_.item_at_slot(*slot) : nullptr;
    if (item == nullptr || item->deleted) {
      position = std::uint64_t{start.clock} + length;
      continue;
    }
    item->deleted = true;
    changed = true;
    current_deletes().add(id.client, item->id.clock, content_length(item->content));
    current_state().deleted.push_back(item->id);
    if (content_countable(item->content)) {
      adjust_length(*item, -static_cast<std::int64_t>(content_length(item->content)));
    }
    if (item->parent_sub.has_value()) {
      // A live key value takes the key with it. Yjs deletes a value whole, so a deleted range that
      // starts inside one cannot happen; the guard keeps a split value from underflowing the count.
      if (Container* box = find_container(item_parent_id(*item), item_root_key(*item));
          box != nullptr && box->key_count > 0) {
        --box->key_count;
      }
      note_key_change(item_parent_id(*item), item_root_key(*item), *item->parent_sub);
    } else {
      note_list_change(item_parent_id(*item), item_root_key(*item));
      if (applying_remote()) {
        if (Container* box = find_container(item_parent_id(*item), item_root_key(*item))) {
          box->markers.clear();
          if (box->has_formatting) {
            current_state().need_formatting_cleanup = true;
          }
        }
      }
    }
    if (content_kind(item->content) == ContentKind::type) {
      append_children(item->id, pending);
    }
    position = std::uint64_t{start.clock} + length;
  }
  return changed;
}

bool Doc::delete_range(ID id, std::uint32_t len) {
  invalidate_deletes();
  std::pmr::vector<std::pair<ID, std::uint32_t>> pending(memory_);
  bool changed = delete_span(id, len, pending);
  while (!pending.empty()) {
    const std::pair<ID, std::uint32_t> next = pending.back();
    pending.pop_back();
    changed = delete_span(next.first, next.second, pending) || changed;
  }
  return changed;
}

void Doc::gc_item(ID id, bool parent_gc) {
  const std::optional<Slot> slot = store_.locate(id);
  if (!slot.has_value()) {
    return;
  }
  Item* item = store_.item_at_slot(*slot);
  if (item == nullptr || !item->deleted) {
    return;
  }
  // tryGcDeleteSet: content an undo manager may still restore is left alone.
  if (item->keep) {
    return;
  }
  const std::uint32_t length = content_length(item->content);
  if (content_kind(item->content) == ContentKind::type) {
    gc_children(item->id);
  }
  if (parent_gc) {
    store_.at(*slot) = Gc{id, struct_length(store_.at(*slot))};
  } else {
    store_.item_at_slot(*slot)->content = Content{ContentDeleted{length}};
  }
  // The struct that carried a redo link is gone; the link would name an item that no longer exists.
  forget_redone(id);
  invalidate_deletes();
}

// A deleted type takes its whole subtree with it, so the walk is a worklist rather than recursion:
// a document can nest far deeper than the stack.
void Doc::gc_children(ID parent) {
  std::pmr::vector<ID> ids(memory_);
  collect_children(parent, ids);
  while (!ids.empty()) {
    const ID id = ids.back();
    ids.pop_back();
    const std::optional<Slot> slot = store_.locate(id);
    if (!slot.has_value()) {
      continue;
    }
    Item* item = store_.item_at_slot(*slot);
    if (item == nullptr || !item->deleted) {
      continue;
    }
    // Yjs's ContentType.gc walks every child, but a kept child is one an undo manager can restore:
    // collecting it would leave the kept ancestors with nothing to restore. Skipping it keeps the
    // "a kept item has kept ancestors" invariant without relying on it.
    if (item->keep) {
      continue;
    }
    const std::uint32_t length = struct_length(store_.at(*slot));
    if (content_kind(item->content) == ContentKind::type) {
      collect_children(item->id, ids);
      clear_container(item->id);
    }
    store_.at(*slot) = Gc{id, length};
    // No link may point at a struct that became a Gc.
    forget_redone(id);
  }
  clear_container(parent);
}

void Doc::collect_garbage(const DeleteSet& deletes) {
  for (const DeleteClient& entry : deletes.clients()) {
    for (const DeleteRange& range : entry.ranges) {
      std::uint64_t position = range.clock;
      const std::uint64_t end = std::uint64_t{range.clock} + range.len;
      while (position < end) {
        const std::optional<Slot> slot = store_.locate(ID{entry.client, static_cast<std::uint32_t>(position)});
        if (!slot.has_value()) {
          break;
        }
        const ID start = struct_id(store_.at(*slot));
        const std::uint32_t length = struct_length(store_.at(*slot));
        gc_item(start, false);
        position = std::uint64_t{start.clock} + length;
      }
    }
  }
}

// The contents merge_structs can fuse: Yjs's Content*.mergeWith all copy the right-hand side in.
bool mergeable_content(const Content& content) {
  switch (content_kind(content)) {
    case ContentKind::deleted:
    case ContentKind::string:
    case ContentKind::json:
    case ContentKind::any:
      return true;
    default:
      return false;
  }
}

// How much room a merged run needs in the left struct: characters for a string, elements otherwise.
std::uint64_t content_slots(const Content& content) {
  if (const auto* string = std::get_if<ContentString>(&content)) {
    return string->text.size();
  }
  if (const auto* json = std::get_if<ContentJson>(&content)) {
    return json->values.size();
  }
  if (const auto* any = std::get_if<ContentAny>(&content)) {
    return any->size();
  }
  return 0;
}

std::uint64_t struct_slots(const Struct& value) {
  const Item* item = std::get_if<Item>(&value);
  return item == nullptr ? 0 : content_slots(item->content);
}

bool Doc::merge_content(Content& left, Content& right) {
  if (auto* deleted = std::get_if<ContentDeleted>(&left)) {
    deleted->len += std::get<ContentDeleted>(right).len;
    return true;
  }
  if (auto* string = std::get_if<ContentString>(&left)) {
    ContentString& tail = std::get<ContentString>(right);
    string->text += tail.text;
    string->utf16_length += tail.utf16_length;
    return true;
  }
  if (auto* json = std::get_if<ContentJson>(&left)) {
    std::pmr::vector<Any>& tail = std::get<ContentJson>(right).values;
    json->values.insert(json->values.end(), std::make_move_iterator(tail.begin()),
                        std::make_move_iterator(tail.end()));
    return true;
  }
  if (auto* any = std::get_if<ContentAny>(&left)) {
    any->append(std::move(std::get<ContentAny>(right)), memory_);
    return true;
  }
  return false;
}

void Doc::reserve_content(Content& target, std::uint64_t added) {
  // A run merges one element at a time, so an exact fit would reallocate and copy the whole run on
  // every append (O(n^2) for n appends). Grow like a JS array instead: half again as much.
  const auto grow = [&added](std::size_t size, std::size_t capacity) {
    const std::size_t needed = size + static_cast<std::size_t>(added);
    return needed > capacity ? std::max(needed, capacity + capacity / 2) : capacity;
  };
  if (auto* string = std::get_if<ContentString>(&target)) {
    string->text.reserve(grow(string->text.size(), string->text.capacity()));
    return;
  }
  if (auto* json = std::get_if<ContentJson>(&target)) {
    json->values.reserve(grow(json->values.size(), json->values.capacity()));
    return;
  }
  if (auto* any = std::get_if<ContentAny>(&target)) {
    any->reserve(grow(any->size(), any->capacity()), memory_);
  }
}

// Every check Item.mergeWith makes before it touches either side. It reads the two structs as they
// are, so a whole run can be checked before anything is merged.
bool Doc::mergeable(Slot left, Slot right) const {
  const Struct& head_side = store_.at(left);
  const Struct& tail_side = store_.at(right);
  if (std::holds_alternative<Gc>(head_side) || std::holds_alternative<Skip>(head_side)) {
    return std::holds_alternative<Gc>(tail_side) == std::holds_alternative<Gc>(head_side) &&
           std::holds_alternative<Skip>(tail_side) == std::holds_alternative<Skip>(head_side);
  }
  const Item* head = std::get_if<Item>(&head_side);
  const Item* tail = std::get_if<Item>(&tail_side);
  if (head == nullptr || tail == nullptr || head->deleted != tail->deleted) {
    return false;
  }
  // Item.mergeWith: a struct an undo manager has already redone keeps its own identity.
  if (redone_of(head->id) != nullptr || redone_of(tail->id) != nullptr) {
    return false;
  }
  if (head->id.client != tail->id.client || head->right != right) {
    return false;
  }
  if (std::uint64_t{head->id.clock} + content_length(head->content) != tail->id.clock) {
    return false;
  }
  if (tail->origin != std::optional<ID>{last_id(*head)} ||
      head->right_origin != tail->right_origin) {
    return false;
  }
  return content_kind(head->content) == content_kind(tail->content) &&
         mergeable_content(tail->content);
}

// Item.mergeWith: the right-hand content joins the left one, and the left struct takes over its
// links and its key.
void Doc::merge_into(Slot left, Slot right) {
  Struct& left_side = store_.at(left);
  Struct& right_side = store_.at(right);
  if (auto* gc_left = std::get_if<Gc>(&left_side)) {
    gc_left->len += std::get<Gc>(right_side).len;
    return;
  }
  if (auto* skip_left = std::get_if<Skip>(&left_side)) {
    skip_left->len += std::get<Skip>(right_side).len;
    return;
  }
  Item* head = std::get_if<Item>(&left_side);
  Item* tail = std::get_if<Item>(&right_side);
  merge_content(head->content, tail->content);
  // Item.mergeWith keeps the flag sticky: a kept struct stays kept whatever it absorbs.
  head->keep = head->keep || tail->keep;
  head->right = tail->right;
  if (head->right != no_slot) {
    if (Item* next = store_.item_at_slot(head->right)) {
      next->left = left;
    }
  }
  if (tail->parent_sub.has_value()) {
    if (Container* box = find_container(item_parent_id(*tail), item_root_key(*tail))) {
      if (const ID* current = box->keys.find(*tail->parent_sub);
          current != nullptr && *current == tail->id) {
        box->keys.assign(*tail->parent_sub, head->id);
      }
    }
  }
}

std::size_t Doc::merge_with_lefts(StructStore::ClientStructs& block, std::size_t position) {
  std::pmr::vector<Slot>& slots = block.structs.slots;
  std::size_t index = position;
  while (index > 0 && mergeable(slots[index - 1], slots[index])) {
    --index;
  }
  const std::size_t merged = position - index;
  if (merged == 0) {
    return 0;
  }
  // The whole run lands in its leftmost struct. Appending one struct at a time into a vector that
  // has to reallocate leaves every intermediate buffer behind in the heap, so a run of N values
  // costs its square in memory; reserving the total once makes it one buffer of N.
  std::uint64_t added = 0;
  for (std::size_t at = index + 1; at <= position; ++at) {
    added += struct_slots(store_.at(slots[at]));
  }
  if (Item* head = std::get_if<Item>(&store_.at(slots[index]))) {
    reserve_content(head->content, added);
  }
  for (std::size_t at = index + 1; at <= position; ++at) {
    merge_into(slots[index], slots[at]);
  }
  for (std::size_t at = index + 1; at <= position; ++at) {
    // Only an item's slot is safe to hand out again: merge_into rewires the neighbours that name it.
    // A merged Gc has no links of its own, but an item spliced in from another container by a hostile
    // origin can still name it, so its slot stays tombstoned rather than being reused for a stranger.
    if (std::holds_alternative<Item>(store_.at(slots[at]))) {
      store_.release(slots[at]);
    } else {
      store_.at(slots[at]) = Struct{};
    }
  }
  slots.erase(slots.begin() + static_cast<std::ptrdiff_t>(index + 1),
              slots.begin() + static_cast<std::ptrdiff_t>(position + 1));
  return merged;
}

// Transaction.js cleanupTransactions merges in this order: the ranges its delete set covers, the
// clients whose state moved during the transaction, then the structs it split.
void Doc::merge_structs(const TransactionState& state) {
  merge_delete_ranges(state.deletes);
  merge_state_ranges(state.before);
  merge_touched(state.touched);
}

// tryMergeDeleteSet: merge backwards from the last struct the range touches.
void Doc::merge_delete_ranges(const DeleteSet& deletes) {
  for (const DeleteClient& entry : deletes.clients()) {
    StructStore::ClientStructs* block = store_.find(entry.client);
    if (block == nullptr || block->structs.size() < 2) {
      continue;
    }
    for (auto range = entry.ranges.rbegin(); range != entry.ranges.rend(); ++range) {
      if (range->len == 0) {
        continue;
      }
      const std::uint64_t last = std::uint64_t{range->clock} + range->len - 1;
      const std::uint32_t capped =
          static_cast<std::uint32_t>(std::min<std::uint64_t>(last, UINT32_MAX));
      std::size_t index = std::min(block->structs.size() - 1, struct_index_at(*block, capped) + 1);
      while (index > 0 && struct_clock(block->structs[index]) >= range->clock) {
        const std::size_t step = 1 + merge_with_lefts(*block, index);
        if (index < step) {
          break;
        }
        index -= step;
      }
    }
  }
}

// The clients whose state moved: merge right to left from the first struct the transaction touched.
void Doc::merge_state_ranges(const StateVector& before) {
  for (StructStore::ClientStructs& block : store_.clients) {
    if (block.structs.size() < 2) {
      continue;
    }
    const std::uint32_t first_change = before.get(block.client);
    if (first_change == store_.state_of(block.client)) {
      continue;
    }
    std::size_t index = block.structs.size() - 1;
    const std::size_t first = std::max<std::size_t>(struct_index_at(block, first_change), 1);
    while (index >= first) {
      const std::size_t step = 1 + merge_with_lefts(block, index);
      if (index < step) {
        break;
      }
      index -= step;
    }
  }
}

// The structs the transaction split: a merge started at the split can cascade one step further.
void Doc::merge_touched(const std::pmr::vector<ID>& touched) {
  for (auto entry = touched.rbegin(); entry != touched.rend(); ++entry) {
    StructStore::ClientStructs* block = store_.find(entry->client);
    if (block == nullptr || block->structs.empty()) {
      continue;
    }
    const std::size_t position = struct_index_at(*block, entry->clock);
    if (position + 1 < block->structs.size() &&
        merge_with_lefts(*block, position + 1) > 1) {
      continue;
    }
    if (position > 0) {
      merge_with_lefts(*block, position);
    }
  }
}
}
