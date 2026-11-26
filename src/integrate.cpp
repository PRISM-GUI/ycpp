// yjs/src/structs/Item.js (getMissing, integrate, delete) and yjs/src/utils/encoding.js integrateStructs
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "ycpp/content.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/item.hpp"
#include "ycpp/store.hpp"
#include "ycpp/utf8.hpp"

namespace ycpp {

namespace {

// simplify: a position holds few concurrent items, so a linear scan beats a hash set. Switch to one
// if a single position ever carries hundreds of conflicting items.
bool holds(const std::pmr::vector<ID>& ids, ID id) {
  return std::find(ids.begin(), ids.end(), id) != ids.end();
}

// simplify: splits land on code point boundaries. Yjs slices JS strings by UTF-16 unit and can cut
// a surrogate pair in half, which UTF-8 cannot represent.
std::size_t utf8_prefix(std::string_view text, std::uint32_t units) {
  std::size_t index = 0;
  std::uint32_t used = 0;
  while (index < text.size() && used < units) {
    const utf8::Decoded decoded = utf8::next(text, index);
    used += decoded.code_point > 0xFFFF ? 2 : 1;
    index += decoded.width;
  }
  return index;
}

template <class T>
std::pmr::vector<T> copy_head(const std::pmr::vector<T>& values, std::size_t count,
                              std::pmr::memory_resource* memory) {
  return std::pmr::vector<T>(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(count),
                             memory);
}

template <class T>
std::pmr::vector<T> copy_tail(const std::pmr::vector<T>& values, std::size_t from,
                              std::pmr::memory_resource* memory) {
  return std::pmr::vector<T>(values.begin() + static_cast<std::ptrdiff_t>(from), values.end(),
                             memory);
}

std::optional<ID> item_parent_id(const Item& item) {
  if (const auto* parent = std::get_if<ParentItem>(&item.parent)) {
    return parent->id;
  }
  return std::nullopt;
}

std::string_view item_root_key(const Item& item) {
  if (const auto* key = std::get_if<ParentKey>(&item.parent)) {
    return key->key;
  }
  return {};
}

ID last_id(const Item& item) {
  const std::uint32_t length = content_length(item.content);
  return length == 1 ? item.id
                     : ID{item.id.client, static_cast<std::uint32_t>(item.id.clock + length - 1)};
}

// findIndexSS: the struct whose clock range holds `clock`.
std::size_t index_of_clock(const StructStore::ClientStructs& block, std::uint32_t clock) {
  std::size_t low = 0;
  std::size_t high = block.structs.size();
  while (low < high) {
    const std::size_t middle = (low + high) / 2;
    if (struct_clock(block.structs[middle]) <= clock) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }
  return low == 0 ? 0 : low - 1;
}

}

Content content_prefix(const Content& content, std::uint32_t len,
                       std::pmr::memory_resource* memory) {
  if (std::holds_alternative<ContentDeleted>(content)) {
    return ContentDeleted{len};
  }
  if (const auto* string = std::get_if<ContentString>(&content)) {
    return ContentString{
        std::pmr::string(string->text.substr(0, utf8_prefix(string->text, len)), memory), len};
  }
  if (const auto* json = std::get_if<ContentJson>(&content)) {
    return ContentJson{copy_head(json->values, len, memory)};
  }
  if (const auto* any = std::get_if<ContentAny>(&content)) {
    return ContentAny{copy_head(any->values, len, memory)};
  }
  return content;
}

Content content_suffix(const Content& content, std::uint32_t from,
                       std::pmr::memory_resource* memory) {
  if (const auto* deleted = std::get_if<ContentDeleted>(&content)) {
    return ContentDeleted{deleted->len - from};
  }
  if (const auto* string = std::get_if<ContentString>(&content)) {
    return ContentString{
        std::pmr::string(string->text.substr(utf8_prefix(string->text, from)), memory),
        string->utf16_length - from};
  }
  if (const auto* json = std::get_if<ContentJson>(&content)) {
    return ContentJson{copy_tail(json->values, from, memory)};
  }
  if (const auto* any = std::get_if<ContentAny>(&content)) {
    return ContentAny{copy_tail(any->values, from, memory)};
  }
  return content;
}

std::string_view utf16_tail(std::string_view text, std::uint32_t units) {
  return text.substr(utf8_prefix(text, units));
}

Doc::Container& Doc::container_root(std::string_view name) {
  if (Container* existing = find_container(std::nullopt, name)) {
    return *existing;
  }
  containers_.push_back(Container{std::nullopt, std::pmr::string(name, memory_), std::nullopt,
                                  std::pmr::vector<std::pair<std::pmr::string, ID>>(memory_)});
  return containers_.back();
}

Doc::Container& Doc::container_item(ID parent) {
  if (Container* existing = find_container(parent, {})) {
    return *existing;
  }
  containers_.push_back(Container{parent, std::pmr::string(memory_), std::nullopt,
                                  std::pmr::vector<std::pair<std::pmr::string, ID>>(memory_)});
  return containers_.back();
}

// simplify: one scan per container lookup. A doc holds few types, so a map from key to container
// would cost more than it saves; revisit if deep trees ever show up here.
Doc::Container* Doc::find_container(std::optional<ID> parent, std::string_view name) {
  for (Container& box : containers_) {
    if (parent.has_value() ? box.parent == parent : (!box.parent.has_value() && box.name == name)) {
      return &box;
    }
  }
  return nullptr;
}

const Doc::Container* Doc::find_container(std::optional<ID> parent, std::string_view name) const {
  for (const Container& box : containers_) {
    if (parent.has_value() ? box.parent == parent
                           : (!box.parent.has_value() && box.name == name)) {
      return &box;
    }
  }
  return nullptr;
}

const Doc::Container* Doc::find_root(std::string_view name) const {
  for (const Container& box : containers_) {
    if (!box.parent.has_value() && box.name == name) {
      return &box;
    }
  }
  return nullptr;
}

// simplify: one scan per key write. A map holds few keys, so a hash map would cost more than it
// saves; revisit if a type with thousands of keys ever shows up in profiles.
void Doc::set_key(Container& box, std::string_view key, ID id) {
  note_key_change(box.parent, box.name, key);
  for (auto& entry : box.keys) {
    if (entry.first == key) {
      entry.second = id;
      return;
    }
  }
  box.keys.emplace_back(std::pmr::string(key, memory_), id);
}

std::optional<std::uint64_t> Doc::missing_client(const Item& item) const {
  if (item.origin.has_value() && item.origin->client != item.id.client &&
      item.origin->clock >= store_.state_of(item.origin->client)) {
    return item.origin->client;
  }
  if (item.right_origin.has_value() && item.right_origin->client != item.id.client &&
      item.right_origin->clock >= store_.state_of(item.right_origin->client)) {
    return item.right_origin->client;
  }
  if (const auto* parent = std::get_if<ParentItem>(&item.parent)) {
    if (parent->id.client != item.id.client &&
        parent->id.clock >= store_.state_of(parent->id.client)) {
      return parent->id.client;
    }
  }
  return std::nullopt;
}

std::optional<ID> Doc::split_at(ID id) {
  Item* item = store_.item_containing(id);
  if (item == nullptr) {
    return std::nullopt;
  }
  if (item->id == id) {
    return item->id;
  }
  const std::uint32_t length = content_length(item->content);
  const std::uint32_t diff = id.clock - item->id.clock;
  if (diff >= length) {
    return std::nullopt;
  }

  const std::optional<ID> parent = item_parent_id(*item);
  const std::string_view name = item_root_key(*item);
  const std::optional<ID> next = item->right;

  Item right = *item;
  right.id = id;
  right.origin = ID{item->id.client, static_cast<std::uint32_t>(id.clock - 1)};
  right.content = content_suffix(item->content, diff, memory_);
  right.left = item->id;
  right.right = next;

  const ID left_id = item->id;
  const bool is_key_value = item->parent_sub.has_value();
  item->content = content_prefix(item->content, diff, memory_);
  item->right = right.id;

  if (next.has_value()) {
    if (Item* neighbour = store_.item_at(*next)) {
      neighbour->left = right.id;
    }
  }
  if (is_key_value) {
    if (Container* box = find_container(parent, name)) {
      for (auto& entry : box->keys) {
        if (entry.second == left_id) {
          entry.second = right.id;
        }
      }
    }
  }
  store_.insert(std::move(right));
  return id;
}

std::optional<ID> Doc::clean_end(ID id) {
  const Item* item = store_.item_containing(id);
  if (item == nullptr) {
    return std::nullopt;
  }
  const ID start = item->id;
  split_at(ID{id.client, static_cast<std::uint32_t>(id.clock + 1)});
  return start;
}

void Doc::integrate_gc(Item item) {
  store_.insert(Gc{item.id, content_length(item.content)});
}

// simplify: scans the container's keys, then walks left through the key's items. A flat map from key
// to its current item would make this O(1); add one when a doc carries many concurrent writers.
std::optional<ID> Doc::key_head(const Container& box, std::string_view key) const {
  std::optional<ID> head;
  for (const auto& entry : box.keys) {
    if (entry.first == key) {
      head = entry.second;
    }
  }
  while (head.has_value()) {
    const Item* node = store_.item_at(*head);
    if (node == nullptr || !node->left.has_value()) {
      break;
    }
    head = node->left;
  }
  return head;
}

void Doc::integrate(Item item) {
  std::optional<ID> left;
  std::optional<ID> right;
  if (item.origin.has_value()) {
    left = clean_end(*item.origin);
  }
  if (item.right_origin.has_value()) {
    right = split_at(*item.right_origin);
  }

  // Item.getMissing: a struct written without a parent block takes it from a neighbour, and a
  // neighbour that is gone (GC) takes the struct with it.
  const Item* origin_item = left.has_value() ? store_.item_at(*left) : nullptr;
  const Item* right_origin_item = right.has_value() ? store_.item_at(*right) : nullptr;
  if ((left.has_value() && origin_item == nullptr) ||
      (right.has_value() && right_origin_item == nullptr)) {
    integrate_gc(std::move(item));
    return;
  }
  if (std::holds_alternative<std::monostate>(item.parent)) {
    const Item* neighbour = origin_item != nullptr ? origin_item : right_origin_item;
    if (neighbour == nullptr) {
      integrate_gc(std::move(item));
      return;
    }
    item.parent = neighbour->parent;
    item.parent_sub = neighbour->parent_sub;
  }

  const std::optional<ID> parent_id = item_parent_id(item);
  Container* box = nullptr;
  if (parent_id.has_value()) {
    if (store_.item_at(*parent_id) == nullptr) {
      integrate_gc(std::move(item));
      return;
    }
    box = &container_item(*parent_id);
  } else if (std::holds_alternative<ParentKey>(item.parent)) {
    box = &container_root(item_root_key(item));
  } else {
    integrate_gc(std::move(item));
    return;
  }

  const bool is_key_value = item.parent_sub.has_value();
  // The list head Yjs starts from: the key's current value walked to the left, or the type's start.
  const std::optional<ID> head =
      is_key_value ? key_head(*box, *item.parent_sub) : std::optional<ID>(box->start);

  const Item* cursor_left = left.has_value() ? store_.item_at(*left) : nullptr;
  const Item* cursor_right = right.has_value() ? store_.item_at(*right) : nullptr;
  const bool misplaced =
      (cursor_left == nullptr && (cursor_right == nullptr || cursor_right->left.has_value())) ||
      (cursor_left != nullptr && cursor_left->right != right);
  if (misplaced) {
    std::optional<ID> cursor = cursor_left != nullptr ? cursor_left->right : head;
    std::pmr::vector<ID> before_origin(memory_);
    std::pmr::vector<ID> conflicting(memory_);
    while (cursor.has_value() && cursor != right) {
      const Item* other = store_.item_at(*cursor);
      if (other == nullptr) {
        break;
      }
      before_origin.push_back(other->id);
      conflicting.push_back(other->id);
      if (item.origin == other->origin) {
        if (other->id.client < item.id.client) {
          left = other->id;
          conflicting.clear();
        } else if (item.right_origin == other->right_origin) {
          break;
        }
      } else if (other->origin.has_value() && holds(before_origin, *other->origin)) {
        if (!holds(conflicting, *other->origin)) {
          left = other->id;
          conflicting.clear();
        }
      } else {
        break;
      }
      cursor = other->right;
    }
  }

  Item* left_node = left.has_value() ? store_.item_at(*left) : nullptr;
  if (left_node != nullptr) {
    item.right = left_node->right;
    left_node->right = item.id;
  } else {
    item.right = head;
    if (!is_key_value) {
      box->start = item.id;
    }
  }
  item.left = left;

  if (item.right.has_value()) {
    if (Item* right_node = store_.item_at(*item.right)) {
      right_node->left = item.id;
    }
  } else if (is_key_value) {
    set_key(*box, *item.parent_sub, item.id);
    if (left.has_value()) {
      const Item* loser = store_.item_at(*left);
      const std::uint32_t loser_length =
          loser != nullptr ? content_length(loser->content) : 1;
      delete_range(*left, loser_length);
    }
  }

  const Item* parent = parent_id.has_value() ? store_.item_at(*parent_id) : nullptr;
  const bool parent_deleted = parent != nullptr && parent->deleted;
  const bool not_key_value = is_key_value && item.right.has_value();
  const std::uint32_t length = content_length(item.content);
  const ID inserted = item.id;
  store_.insert(std::move(item));

  if (parent_deleted || not_key_value) {
    delete_range(inserted, length);
  }
}

bool Doc::delete_range(ID id, std::uint32_t len) {
  // Deleting a type deletes its children, which may be types of their own: a worklist keeps that
  // from using the stack, so a deeply nested document cannot blow it.
  std::pmr::vector<std::pair<ID, std::uint32_t>> pending(memory_);
  pending.emplace_back(id, len);
  bool changed = false;
  while (!pending.empty()) {
    const std::pair<ID, std::uint32_t> span = pending.back();
    pending.pop_back();
    changed = delete_span(span.first, span.second, pending) || changed;
  }
  return changed;
}

bool Doc::delete_span(ID id, std::uint32_t len,
                      std::pmr::vector<std::pair<ID, std::uint32_t>>& pending) {
  const std::uint64_t end = std::uint64_t{id.clock} + len;
  std::uint64_t position = id.clock;
  bool changed = false;
  while (position < end) {
    const std::optional<ItemRef> ref =
        store_.locate(ID{id.client, static_cast<std::uint32_t>(position)});
    if (!ref.has_value()) {
      break;
    }
    const std::uint32_t clock = struct_clock(store_.at(*ref));
    const std::uint32_t length = struct_length(store_.at(*ref));
    if (clock < position) {
      if (std::holds_alternative<Item>(store_.at(*ref))) {
        split_at(ID{id.client, static_cast<std::uint32_t>(position)});
        continue;
      }
      // A GC or Skip struct is already gone; nothing to split.
      position = std::uint64_t{clock} + length;
      continue;
    }
    std::uint32_t covered = length;
    if (std::uint64_t{clock} + covered > end) {
      split_at(ID{id.client, static_cast<std::uint32_t>(end)});
      covered = static_cast<std::uint32_t>(end - clock);
    }
    if (Item* item = std::get_if<Item>(&store_.at(*ref)); item != nullptr && !item->deleted) {
      item->deleted = true;
      current_deletes().add(id.client, clock, covered);
      changed = true;
      if (item->parent_sub.has_value()) {
        if (const auto* root_key = std::get_if<ParentKey>(&item->parent)) {
          note_key_change(std::nullopt, root_key->key, *item->parent_sub);
        } else if (const auto* parent_item = std::get_if<ParentItem>(&item->parent)) {
          note_key_change(parent_item->id, {}, *item->parent_sub);
        }
      }
      if (content_kind(item->content) == ContentKind::type) {
        append_children(item->id, pending);
      }
    }
    position = std::uint64_t{clock} + covered;
  }
  return changed;
}

void Doc::append_children(ID parent, std::pmr::vector<std::pair<ID, std::uint32_t>>& pending) {
  std::pmr::vector<ID> ids(memory_);
  collect_children(parent, ids);
  for (const ID& child : ids) {
    if (const Item* item = store_.item_at(child)) {
      pending.emplace_back(child, content_length(item->content));
    }
  }
}

// ContentType.delete and ContentType.gc walk a type the same way: its list from the start, then each
// key's chain from the current value leftwards.
void Doc::collect_children(ID parent, std::pmr::vector<ID>& ids) {
  const Container* box = find_container(parent, {});
  if (box == nullptr) {
    return;
  }
  std::optional<ID> cursor = box->start;
  while (cursor.has_value()) {
    const Item* item = store_.item_at(*cursor);
    if (item == nullptr) {
      break;
    }
    ids.push_back(*cursor);
    cursor = item->right;
  }
  for (const auto& entry : box->keys) {
    std::optional<ID> key = entry.second;
    while (key.has_value()) {
      const Item* item = store_.item_at(*key);
      if (item == nullptr) {
        break;
      }
      ids.push_back(*key);
      key = item->left;
    }
  }
}

void Doc::gc_item(ID id, bool parent_gc) {
  const std::optional<ItemRef> ref = store_.locate(id);
  if (!ref.has_value()) {
    return;
  }
  Item* item = std::get_if<Item>(&store_.at(*ref));
  if (item == nullptr || !item->deleted) {
    return;
  }
  if (content_kind(item->content) == ContentKind::type) {
    gc_children(item->id);
  }
  if (parent_gc) {
    store_.at(*ref) = Gc{id, struct_length(store_.at(*ref))};
    return;
  }
  if (!std::holds_alternative<ContentDeleted>(item->content)) {
    item->content = ContentDeleted{content_length(item->content)};
  }
}

void Doc::gc_children(ID parent) {
  // Same worklist reason as delete_range: the children of a type may be types many levels deep.
  std::pmr::vector<ID> pending(memory_);
  collect_children(parent, pending);
  clear_container(parent);
  while (!pending.empty()) {
    const ID child = pending.back();
    pending.pop_back();
    const std::optional<ItemRef> ref = store_.locate(child);
    if (!ref.has_value()) {
      continue;
    }
    Item* item = std::get_if<Item>(&store_.at(*ref));
    if (item == nullptr || !item->deleted) {
      continue;
    }
    if (content_kind(item->content) == ContentKind::type) {
      collect_children(child, pending);
      clear_container(child);
    }
    store_.at(*ref) = Gc{child, struct_length(store_.at(*ref))};
  }
}

void Doc::clear_container(ID parent) {
  if (Container* box = find_container(parent, {})) {
    box->start.reset();
    box->keys.clear();
  }
}

void Doc::collect_garbage(const DeleteSet& deletes) {
  for (const DeleteClient& entry : deletes.clients()) {
    for (const DeleteRange& range : entry.ranges) {
      const std::uint64_t end = std::uint64_t{range.clock} + range.len;
      std::uint64_t position = range.clock;
      while (position < end) {
        const std::optional<ItemRef> ref =
            store_.locate(ID{entry.client, static_cast<std::uint32_t>(position)});
        if (!ref.has_value()) {
          break;
        }
        const std::uint32_t clock = struct_clock(store_.at(*ref));
        const std::uint32_t length = struct_length(store_.at(*ref));
        if (Item* item = std::get_if<Item>(&store_.at(*ref));
            item != nullptr && item->deleted) {
          gc_item(item->id, false);
        }
        position = std::uint64_t{clock} + length;
      }
    }
  }
}

bool Doc::merge_content(Content& left, const Content& right) {
  if (auto* deleted = std::get_if<ContentDeleted>(&left)) {
    deleted->len += std::get<ContentDeleted>(right).len;
    return true;
  }
  if (auto* string = std::get_if<ContentString>(&left)) {
    const ContentString& tail = std::get<ContentString>(right);
    string->text += tail.text;
    string->utf16_length += tail.utf16_length;
    return true;
  }
  if (auto* json = std::get_if<ContentJson>(&left)) {
    const std::pmr::vector<Any>& tail = std::get<ContentJson>(right).values;
    json->values.insert(json->values.end(), tail.begin(), tail.end());
    return true;
  }
  if (auto* any = std::get_if<ContentAny>(&left)) {
    const std::pmr::vector<Any>& tail = std::get<ContentAny>(right).values;
    any->values.insert(any->values.end(), tail.begin(), tail.end());
    return true;
  }
  return false;
}

bool Doc::merge_pair(Struct& left, Struct& right) {
  if (auto* gc_left = std::get_if<Gc>(&left)) {
    const auto* gc_right = std::get_if<Gc>(&right);
    if (gc_right == nullptr) {
      return false;
    }
    gc_left->len += gc_right->len;
    return true;
  }
  if (auto* skip_left = std::get_if<Skip>(&left)) {
    const auto* skip_right = std::get_if<Skip>(&right);
    if (skip_right == nullptr) {
      return false;
    }
    skip_left->len += skip_right->len;
    return true;
  }
  Item* head = std::get_if<Item>(&left);
  Item* tail = std::get_if<Item>(&right);
  if (head == nullptr || tail == nullptr || head->deleted != tail->deleted) {
    return false;
  }
  if (head->id.client != tail->id.client || head->right != std::optional<ID>{tail->id}) {
    return false;
  }
  if (std::uint64_t{head->id.clock} + content_length(head->content) != tail->id.clock) {
    return false;
  }
  if (tail->origin != std::optional<ID>{last_id(*head)} ||
      head->right_origin != tail->right_origin) {
    return false;
  }
  if (content_kind(head->content) != content_kind(tail->content) ||
      !merge_content(head->content, tail->content)) {
    return false;
  }
  head->right = tail->right;
  if (head->right.has_value()) {
    if (Item* next = store_.item_at(*head->right)) {
      next->left = head->id;
    }
  }
  if (tail->parent_sub.has_value()) {
    if (Container* box = find_container(item_parent_id(*tail), item_root_key(*tail))) {
      for (auto& entry : box->keys) {
        if (entry.first == *tail->parent_sub && entry.second == tail->id) {
          entry.second = head->id;
        }
      }
    }
  }
  return true;
}

std::size_t Doc::merge_with_lefts(StructStore::ClientStructs& block, std::size_t position) {
  std::size_t index = position;
  while (index > 0 && merge_pair(block.structs[index - 1], block.structs[index])) {
    --index;
  }
  const std::size_t merged = position - index;
  if (merged != 0) {
    const auto from = block.structs.begin() + static_cast<std::ptrdiff_t>(position + 1 - merged);
    const auto to = block.structs.begin() + static_cast<std::ptrdiff_t>(position + 1);
    block.structs.erase(from, to);
  }
  return merged;
}

void Doc::merge_structs(const DeleteSet& deletes, const StateVector& before) {
  for (const DeleteClient& entry : deletes.clients()) {
    StructStore::ClientStructs* block = store_.find(entry.client);
    if (block == nullptr || block->structs.empty()) {
      continue;
    }
    for (const DeleteRange& range : entry.ranges) {
      const std::uint32_t last = static_cast<std::uint32_t>(std::min<std::uint64_t>(
          std::uint64_t{range.clock} + range.len - 1, std::numeric_limits<std::uint32_t>::max()));
      std::size_t most_right = std::min(block->structs.size() - 1,
                                       index_of_clock(*block, last) + 1);
      std::size_t index = most_right;
      while (index > 0 && struct_clock(block->structs[index]) >= range.clock) {
        const std::size_t step = 1 + merge_with_lefts(*block, index);
        if (index < step) {
          break;
        }
        index -= step;
      }
    }
  }
  for (StructStore::ClientStructs& block : store_.clients) {
    const std::uint32_t clock = before.get(block.client);
    if (block.structs.empty() || store_.state_of(block.client) == clock) {
      continue;
    }
    const std::size_t first = std::max<std::size_t>(1, index_of_clock(block, clock));
    std::size_t index = block.structs.size() - 1;
    while (index >= first) {
      const std::size_t step = 1 + merge_with_lefts(block, index);
      if (index < step) {
        break;
      }
      index -= step;
    }
  }
}

}
