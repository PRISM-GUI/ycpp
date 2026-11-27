// yjs/src/types/YText.js cleanupYTextAfterTransaction: the store-side half of the text type. It stays
// compiled in a build without the text API because pruning redundant format items is part of relaying
// a document: a peer that skipped it would re-emit different state bytes than the Yjs peers it talks to.
#include "ycpp/text.hpp"

#include <algorithm>
#include <string_view>
#include <utility>

#include "text_shared.hpp"
#include "ycpp/content.hpp"
#include "ycpp/item.hpp"
#include "ycpp/store.hpp"

namespace ycpp {

namespace text_detail {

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

bool same_attr(const AnyMap& attributes, std::string_view key, const Any& value) {
  const Any* found = attr_get(attributes, key);
  if (found == nullptr) {
    return value.kind() == AnyKind::null;
  }
  return *found == value;
}

bool is_format(const Content& content) { return content_kind(content) == ContentKind::format; }

bool countable(const Item& item) { return !item.deleted && content_countable(item.content); }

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

}  // namespace text_detail

using namespace text_detail;

TextRef::TextRef(Doc* doc, std::optional<ID> parent, std::string_view name)
    : doc_(doc), parent_(parent), name_(name, doc->memory_) {}

Doc::Container& TextRef::box() const {
  return parent_.has_value() ? doc_->container_item(*parent_) : doc_->container_root(name_);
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

}  // namespace ycpp
